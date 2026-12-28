/*
 * Copyright (C) 2020-present ScyllaDB
 */

/*
 * SPDX-License-Identifier: LicenseRef-ScyllaDB-Source-Available-1.1
 */

#undef SEASTAR_TESTING_MAIN
#include <seastar/testing/test_case.hh>

#include "tracing/tracing.hh"
#include "tracing/trace_state.hh"

#include "test/lib/cql_test_env.hh"
#include "test/lib/eventually.hh"
#include "cql3/result_set.hh"
#include "transport/messages/result_message.hh"

BOOST_AUTO_TEST_SUITE(tracing_test)

future<> do_with_tracing_env(std::function<future<>(cql_test_env&)> func, cql_test_config cfg_in = {}) {
    return do_with_cql_env_thread([func](auto &env) {
        sharded<tracing::tracing>& tracing = tracing::tracing::tracing_instance();
        tracing.start(sstring("trace_keyspace_helper")).get();
        auto stop = defer([&tracing] noexcept { tracing.stop().get(); });
        tracing.invoke_on_all(&tracing::tracing::start, std::ref(env.qp()), std::ref(env.migration_manager())).get();
        func(env).get();
    }, std::move(cfg_in));
}

SEASTAR_TEST_CASE(tracing_respect_events) {
    return do_with_tracing_env([](auto &e) {
        tracing::tracing &t = tracing::tracing::get_local_tracing_instance();

        t.set_ignore_trace_events(false);
        BOOST_CHECK(!t.ignore_trace_events_enabled());

        // create session
        tracing::trace_state_props_set trace_props;
        trace_props.set(tracing::trace_state_props::log_slow_query);
        trace_props.set(tracing::trace_state_props::full_tracing);

        tracing::trace_state_ptr trace_state1 = t.create_session(tracing::trace_type::QUERY, trace_props);
        tracing::begin(trace_state1, "begin", gms::inet_address());

        tracing::trace(trace_state1, "trace 1");
        BOOST_CHECK_EQUAL(trace_state1->events_size(), 1);
        BOOST_CHECK(tracing::make_trace_info(trace_state1) != std::nullopt);

        // disable tracing events, it must be ignored for full tracing
        t.set_ignore_trace_events(true);
        BOOST_CHECK(t.ignore_trace_events_enabled());

        tracing::trace_state_ptr trace_state2 = t.create_session(tracing::trace_type::QUERY, trace_props);
        tracing::begin(trace_state2, "begin", gms::inet_address());

        tracing::trace(trace_state2, "trace 1");
        BOOST_CHECK_EQUAL(trace_state2->events_size(), 1);
        BOOST_CHECK(tracing::make_trace_info(trace_state2) != std::nullopt);

        return make_ready_future<>();
    });
}

// Events recorded before tracing::start() must reach the tables once it is called.
SEASTAR_TEST_CASE(tracing_records_events_before_start) {
    return do_with_cql_env_thread([](cql_test_env& env) {
        sharded<tracing::tracing>& tracing = tracing::tracing::tracing_instance();
        tracing.start(sstring("trace_keyspace_helper")).get();
        auto stop = defer([&tracing] noexcept { tracing.stop().get(); });

        tracing::trace_state_props_set trace_props;
        trace_props.set(tracing::trace_state_props::full_tracing);
        trace_props.set(tracing::trace_state_props::write_on_close);
        auto trace_state = tracing.local().create_session(tracing::trace_type::QUERY, trace_props);
        BOOST_REQUIRE(trace_state);
        const auto session_id = trace_state->session_id();
        tracing::begin(trace_state, "begin", gms::inet_address());
        tracing::trace(trace_state, "recorded before start");
        trace_state = nullptr;

        tracing.invoke_on_all(&tracing::tracing::start, std::ref(env.qp()), std::ref(env.migration_manager())).get();

        const auto query = format("SELECT activity FROM system_traces.events WHERE session_id = {}", session_id);
        BOOST_REQUIRE(eventually_true([&] {
            auto msg = env.execute_cql(query).get();
            auto rows = dynamic_pointer_cast<cql_transport::messages::result_message::rows>(msg);
            return rows && rows->rs().result_set().rows().size() == 1;
        }));
    });
}

// The records kept for a start() that never comes must not block stop().
SEASTAR_TEST_CASE(tracing_stops_without_start) {
    return do_with_cql_env_thread([](cql_test_env& env) {
        sharded<tracing::tracing>& tracing = tracing::tracing::tracing_instance();
        tracing.start(sstring("trace_keyspace_helper")).get();

        tracing::trace_state_props_set trace_props;
        trace_props.set(tracing::trace_state_props::full_tracing);
        auto trace_state = tracing.local().create_session(tracing::trace_type::QUERY, trace_props);
        tracing::begin(trace_state, "begin", gms::inet_address());
        tracing::trace(trace_state, "never written");
        trace_state = nullptr;

        tracing.stop().get();
    });
}

SEASTAR_TEST_CASE(tracing_slow_query_fast_mode) {
    return do_with_tracing_env([](auto &e) {
        tracing::tracing &t = tracing::tracing::get_local_tracing_instance();

        // disable tracing events
        t.set_ignore_trace_events(true);
        BOOST_CHECK(t.ignore_trace_events_enabled());

        // create session
        tracing::trace_state_props_set trace_props;
        trace_props.set(tracing::trace_state_props::log_slow_query);

        tracing::trace_state_ptr trace_state = t.create_session(tracing::trace_type::QUERY, trace_props);
        tracing::begin(trace_state, "begin", gms::inet_address());

        // check no event created
        tracing::trace(trace_state, "trace 1");
        BOOST_CHECK_EQUAL(trace_state->events_size(), 0);
        BOOST_CHECK(tracing::make_trace_info(trace_state) == std::nullopt);

        return make_ready_future<>();
    });
}

BOOST_AUTO_TEST_SUITE_END()
