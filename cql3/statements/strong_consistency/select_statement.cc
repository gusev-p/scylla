/*
 * Copyright (C) 2025-present ScyllaDB
 */

/*
 * SPDX-License-Identifier: LicenseRef-ScyllaDB-Source-Available-1.1
 */

#include "select_statement.hh"

#include "db/consistency_level_type.hh"
#include "query/query-request.hh"
#include "cql3/query_processor.hh"
#include "replica/database.hh"
#include "service/pager/query_pagers.hh"
#include "service/storage_proxy.hh"
#include "service/strong_consistency/coordinator.hh"
#include "cql3/statements/strong_consistency/statement_helpers.hh"
#include "utils/on_internal_error.hh"

#include <seastar/coroutine/as_future.hh>
#include <seastar/coroutine/exception.hh>
#include <seastar/coroutine/try_future.hh>

namespace cql3::statements::strong_consistency {

using result_message = cql_transport::messages::result_message;

static void validate_read_consistency_level(const db::consistency_level& cl) {
    switch (cl) {
    case db::consistency_level::QUORUM:
    case db::consistency_level::LOCAL_QUORUM:
    case db::consistency_level::ONE:
    case db::consistency_level::LOCAL_ONE:
        return;
    default:
        throw exceptions::invalid_request_exception("Strongly consistent reads must use QUORUM/LOCAL_QUORUM or ONE/LOCAL_ONE consistency level");
    }
}

future<::shared_ptr<result_message>> select_statement::do_execute(query_processor& qp,
        service::query_state& state, 
        const query_options& options) const
{
    validate_read_consistency_level(options.get_consistency());

    const auto key_ranges = _restrictions->get_partition_key_ranges(options);
    if (key_ranges.size() != 1 || !query::is_single_partition(key_ranges[0])) {
        throw exceptions::invalid_request_exception("Strongly consistent queries can only target a single partition");
    }
    const auto now = gc_clock::now();
    auto slice = make_partition_slice(options);
    // The client gets the whole result at once, so the read is bounded like an unpaged
    // regular read: by max_memory_for_unlimited_query_{soft,hard}_limit.
    auto max_result_size = qp.proxy().get_max_result_size(slice);
    auto read_command = make_lw_shared<query::read_command>(
        _query_schema->id(),
        _query_schema->version(),
        std::move(slice),
        max_result_size,
        query::tombstone_limit(query::tombstone_limit::max),
        query::row_limit(get_inner_loop_limit(get_limit(options, _limit), _selection->is_aggregate())),
        query::partition_limit(query::max_partitions),
        now,
        tracing::make_trace_info(state.get_trace_state()),
        query_id::create_null_id(),
        query::is_first_page::no,
        options.get_timestamp(state));
    const auto timeout = request_deadline(options, get_timeout(state.get_client_state(), options));
    const auto tablet_version_block = tablet_version_block_for(state, options, may_use_token_aware_routing());
    auto [coordinator, holder] = qp.acquire_strongly_consistent_coordinator();

    using namespace service::strong_consistency;

    // A filter drops rows only after the read, and an aggregate, GROUP BY included, needs
    // every row it aggregates, so neither can stop the read at LIMIT. Such a read pages
    // through the partition, like the regular path, until it has LIMIT rows that pass the
    // filter or runs out of rows. The other reads apply LIMIT in a single read.
    if (!needs_post_filtering() && !_selection->is_aggregate() && !has_group_by()) {
        auto result_or_redirect = co_await coordinator.get().query(_query_schema, *read_command,
            key_ranges, options.get_consistency(), state.get_trace_state(), timeout, state.get_client_state().get_abort_source(),
            tablet_version_block);

        if (auto* redirect = get_if<need_redirect>(&result_or_redirect)) {
            bool is_write = false;
            co_return co_await redirect_statement(qp, options, redirect->target, timeout, is_write, coordinator.get().get_stats(), std::move(redirect->on_forwarding_finished));
        }

        auto& query_result = get<coordinator::query_result>(result_or_redirect);
        auto result = co_await process_results(std::move(query_result.result), read_command, options, now);
        if (query_result.routing_info) {
            result->add_tablet_info_v2(std::move(*query_result.routing_info));
        }
        co_return std::move(result);
    }

    // All pages continue this querier, so they read one snapshot of the partition, the one
    // the first page's read barrier made current. replica::database::query() says why the
    // read has to hold the table with read_op while the querier lives.
    auto* table = _schema->maybe_table();
    if (!table) {
        co_await coroutine::return_exception(exceptions::table_not_defined_exception(keyspace(), column_family()));
    }
    std::optional<replica::querier> querier;
    auto read_op = table->read_in_progress();
    std::optional<need_redirect> redirect;
    std::optional<locator::tablet_routing_info_v2> routing_info;
    // The pages are bounded like the single read the client gets the whole result from:
    // by max_memory_for_unlimited_query_hard_limit, over all pages together.
    const uint64_t hard_limit = read_command->max_result_size->hard_limit;
    uint64_t bytes_read = 0;
    bool first_page = true;

    auto query_page = [&] (service::storage_proxy&, schema_ptr schema, lw_shared_ptr<query::read_command> cmd,
            dht::partition_range_vector ranges, db::consistency_level cl, service::storage_proxy_coordinator_query_options,
            std::optional<service::cas_shard>) -> future<exceptions::coordinator_result<service::storage_proxy_coordinator_query_result>> {
        if (ranges.empty()) {
            // The pager has read the partition to its end and has no range left, e.g. after
            // the only row of a table without clustering columns.
            co_return service::storage_proxy_coordinator_query_result(make_foreign(make_lw_shared<query::result>()));
        }
        if (!std::exchange(first_page, false) && !querier) {
            // A new querier would read a newer snapshot than the earlier pages did.
            utils::on_internal_error(format("Strongly consistent read of {}.{} asks for a page after its querier is gone",
                    schema->ks_name(), schema->cf_name()));
        }
        auto page_or_redirect = co_await coordinator.get().query(schema, *cmd, ranges, cl, state.get_trace_state(), timeout,
                state.get_client_state().get_abort_source(), tablet_version_block, &querier);

        if (auto* redirect_to = get_if<need_redirect>(&page_or_redirect)) {
            // Only the first page can be redirected. An empty page ends the pager's loop,
            // and its result is dropped for the redirect.
            redirect = std::move(*redirect_to);
            co_return service::storage_proxy_coordinator_query_result(make_foreign(make_lw_shared<query::result>()));
        }

        auto& page = get<coordinator::query_result>(page_or_redirect);
        if (page.routing_info) {
            routing_info = std::move(page.routing_info);
        }
        bytes_read += page.result->buf().size();
        if (bytes_read > hard_limit) {
            co_return coroutine::exception(std::make_exception_ptr(std::runtime_error(format(
                    "Memory usage of unpaged query exceeds hard limit of {} (configured via max_memory_for_unlimited_query_hard_limit)",
                    hard_limit))));
        }
        co_return service::storage_proxy_coordinator_query_result(make_foreign(std::move(page.result)));
    };

    read_command->slice.options.set<query::partition_slice::option::allow_short_read>();
    auto pager = service::pager::query_pagers::pager(qp.proxy(), _query_schema, _selection, state, options, read_command,
            key_ranges, needs_post_filtering() ? _restrictions : nullptr, {}, query_page);
    auto result_future = co_await coroutine::as_future(execute_aggregate_or_nonpaged_filtering(std::move(pager), options, now,
            qp.get_cql_config().select_internal_page_size, timeout, get_limit(options, _limit)));
    if (querier) {
        co_await querier->close();
    }
    // Lets a drop of the table proceed while a redirected statement is forwarded.
    read_op = {};
    auto result = co_await coroutine::try_future(std::move(result_future));

    if (redirect) {
        bool is_write = false;
        co_return co_await redirect_statement(qp, options, redirect->target, timeout, is_write, coordinator.get().get_stats(), std::move(redirect->on_forwarding_finished));
    }
    if (routing_info) {
        result->add_tablet_info_v2(std::move(*routing_info));
    }
    co_return std::move(result);
}

}
