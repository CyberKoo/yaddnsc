//
// Unit tests for quic::detail::StreamState directional half-close, reset,
// lifecycle precedence, and parent-connection binding state transitions.
//

#include "config_cmake.h"

#if YADDNSC_HAS_QUIC

#include <cstdint>
#include <optional>

#include <gtest/gtest.h>

#include "infrastructure/network/quic/detail/stream_state.h"
#include "infrastructure/network/quic/error_classifier.h"
#include "infrastructure/network/transport/quic_stream.h"

namespace {

using net::MAX_QUIC_APP_ERROR_CODE;
using net::QuicStreamErrorCode;
using net::QuicStreamState;
using net::QuicStreamType;
using net::quic::StreamDirection;
using net::quic::detail::ConnectionBinding;
using net::quic::detail::StreamLifecycle;
using net::quic::detail::StreamState;
using net::quic::detail::WriteCancelPolicy;

TEST(QuicStreamStateTest, InitialDirectionalCapabilities_RespectTypeAndInitiator) {
    const StreamState bidi(0U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    EXPECT_TRUE(bidi.can_read());
    EXPECT_TRUE(bidi.can_write());
    EXPECT_TRUE(bidi.write_open());
    EXPECT_EQ(bidi.observable_state(/*conn_connected=*/true), QuicStreamState::OPEN);
    EXPECT_TRUE(bidi.connected(/*conn_connected=*/true));
    EXPECT_FALSE(bidi.connected(/*conn_connected=*/false));

    const StreamState local_uni(2U, QuicStreamType::UNI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    EXPECT_FALSE(local_uni.can_read());
    EXPECT_TRUE(local_uni.can_write());
    EXPECT_EQ(local_uni.check_read_preconditions(/*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::INVALID_STATE);

    const StreamState peer_uni(3U, QuicStreamType::UNI, /*is_local=*/false, WriteCancelPolicy::RETRY_SAFE);
    EXPECT_TRUE(peer_uni.can_read());
    EXPECT_FALSE(peer_uni.can_write());
    EXPECT_FALSE(peer_uni.write_open());
    EXPECT_EQ(peer_uni
                  .check_write_preconditions(/*allow_already_finished=*/false, /*conn_ok=*/true,
                                             /*has_ssl=*/true)
                  ->code(),
              QuicStreamErrorCode::INVALID_STATE);
    EXPECT_EQ(peer_uni.check_reset_preconditions(0U, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::INVALID_STATE);
}

TEST(QuicStreamStateTest, HalfCloseAndDirectionGuards_FollowIndependentLifecycle) {
    StreamState state(4U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);

    {
        const StreamState::DirectionGuard read_guard(state, StreamDirection::READ);
        EXPECT_TRUE(state.read_in_progress());
        EXPECT_TRUE(state.any_op_in_progress());
        EXPECT_EQ(state.check_read_preconditions(/*conn_ok=*/true, /*has_ssl=*/true)->code(),
                  QuicStreamErrorCode::INVALID_STATE);

        const StreamState::DirectionGuard write_guard(state, StreamDirection::WRITE);
        EXPECT_TRUE(state.write_in_progress());
        EXPECT_EQ(state
                      .check_write_preconditions(/*allow_already_finished=*/false, /*conn_ok=*/true,
                                                 /*has_ssl=*/true)
                      ->code(),
                  QuicStreamErrorCode::INVALID_STATE);
    }
    EXPECT_FALSE(state.any_op_in_progress());

    state.on_local_fin();
    EXPECT_TRUE(state.write_finished());
    EXPECT_EQ(state.observable_state(/*conn_connected=*/true), QuicStreamState::HALF_CLOSED_LOCAL);
    EXPECT_FALSE(state.both_sides_finished());
    EXPECT_EQ(
        state.check_write_preconditions(/*allow_already_finished=*/false, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
        QuicStreamErrorCode::CLOSED);
    EXPECT_FALSE(state.check_write_preconditions(/*allow_already_finished=*/true, /*conn_ok=*/false, /*has_ssl=*/false)
                     .has_value());
    EXPECT_EQ(state.check_reset_preconditions(1U, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::INVALID_STATE);

    state.on_remote_fin();
    EXPECT_TRUE(state.both_sides_finished());
    EXPECT_TRUE(state.both_sides_terminated());
    EXPECT_EQ(state.observable_state(/*conn_connected=*/true), QuicStreamState::CLOSED);
    EXPECT_EQ(state.check_read_preconditions(/*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::END_OF_STREAM);
    EXPECT_EQ(state.check_reset_preconditions(1U, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::CLOSED);
}

TEST(QuicStreamStateTest, RemoteAndLocalResets_PreserveIndependentCodesAndPrecedence) {
    StreamState state(8U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RESET_STREAM);

    EXPECT_TRUE(state.should_reset_on_cancelled_write(/*has_ssl=*/true, /*conn_ok=*/true));
    EXPECT_FALSE(state.should_reset_on_cancelled_write(/*has_ssl=*/false, /*conn_ok=*/true));

    state.on_remote_read_reset(0x1111U);
    EXPECT_EQ(state.observable_state(/*conn_connected=*/true), QuicStreamState::RESET);
    EXPECT_FALSE(state.both_sides_terminated());
    const auto read_err = state.check_read_preconditions(/*conn_ok=*/true, /*has_ssl=*/true);
    ASSERT_TRUE(read_err.has_value());
    EXPECT_EQ(read_err->code(), QuicStreamErrorCode::STREAM_RESET);
    EXPECT_EQ(read_err->app_error_code(), 0x1111U);

    state.on_remote_write_reset(0x2222U);
    EXPECT_TRUE(state.both_sides_terminated());
    const auto write_err = state.check_write_preconditions(/*allow_already_finished=*/false, /*conn_ok=*/true,
                                                           /*has_ssl=*/true);
    ASSERT_TRUE(write_err.has_value());
    EXPECT_EQ(write_err->code(), QuicStreamErrorCode::STREAM_RESET);
    EXPECT_EQ(write_err->app_error_code(), 0x2222U);
    EXPECT_EQ(state.check_reset_preconditions(0U, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::STREAM_RESET);

    StreamState local_reset_state(12U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    EXPECT_FALSE(local_reset_state.should_reset_on_cancelled_write(/*has_ssl=*/true, /*conn_ok=*/true));
    EXPECT_EQ(local_reset_state
                  .check_reset_preconditions(MAX_QUIC_APP_ERROR_CODE + 1U, /*conn_ok=*/true,
                                             /*has_ssl=*/true)
                  ->code(),
              QuicStreamErrorCode::INVALID_STATE);
    local_reset_state.on_local_reset(0x42U);
    EXPECT_EQ(local_reset_state.lifecycle(), StreamLifecycle::LOCAL_RESET);
    EXPECT_EQ(local_reset_state.observable_state(/*conn_connected=*/true), QuicStreamState::RESET);
    EXPECT_EQ(local_reset_state.check_active_state(StreamDirection::READ, /*conn_ok=*/true, /*has_ssl=*/true)
                  ->app_error_code(),
              0x42U);
    EXPECT_EQ(local_reset_state.check_active_state(StreamDirection::WRITE, /*conn_ok=*/true, /*has_ssl=*/true)
                  ->app_error_code(),
              0x42U);
    EXPECT_EQ(local_reset_state.check_wait_failure_lifecycle()->app_error_code(), 0x42U);

    // Connection failure does not override LOCAL_RESET, while local close does.
    local_reset_state.on_connection_failed(0x99U);
    EXPECT_EQ(local_reset_state.lifecycle(), StreamLifecycle::LOCAL_RESET);
    EXPECT_TRUE(local_reset_state.on_local_close());
    EXPECT_FALSE(local_reset_state.on_local_close());
    EXPECT_EQ(local_reset_state.lifecycle(), StreamLifecycle::LOCAL_CLOSED);
    EXPECT_EQ(local_reset_state.observable_state(/*conn_connected=*/true), QuicStreamState::CLOSED);
    EXPECT_EQ(local_reset_state.check_wait_failure_lifecycle()->code(), QuicStreamErrorCode::CLOSED);
}

TEST(QuicStreamStateTest, ConnectionFailureAndBinding_TrackStaleFailedAndBackfillCode) {
    StreamState state(16U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    state.mark_registered();
    EXPECT_EQ(state.binding(), ConnectionBinding::REGISTERED);

    state.on_connection_failed(std::nullopt);
    EXPECT_EQ(state.lifecycle(), StreamLifecycle::CONNECTION_FAILED);
    EXPECT_FALSE(state.connection_failed_error(std::nullopt).app_error_code().has_value());
    EXPECT_EQ(state.connection_failed_error(0x88U).app_error_code(), 0x88U);
    EXPECT_EQ(state.observable_state(/*conn_connected=*/true), QuicStreamState::FAILED);
    EXPECT_FALSE(state.check_wait_failure_lifecycle().has_value());

    // First observed peer close code backfills when initially absent.
    EXPECT_TRUE(state.on_connection_teardown(0x77U, /*mark_stale_failed=*/true));
    EXPECT_EQ(state.binding(), ConnectionBinding::STALE_FAILED_COUNTED);
    EXPECT_EQ(state.connection_failed_error(0x99U).app_error_code(), 0x77U);

    const auto err = state.check_active_state(StreamDirection::READ, /*conn_ok=*/false, /*has_ssl=*/false);
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ(err->code(), QuicStreamErrorCode::CONNECTION_FAILED);
    EXPECT_EQ(err->app_error_code(), 0x77U);

    const auto detach_stale = state.take_detach_actions();
    EXPECT_FALSE(detach_stale.unregister);
    EXPECT_TRUE(detach_stale.release_stale_failed);
    EXPECT_EQ(state.binding(), ConnectionBinding::DETACHED);

    // Already-terminated streams are not counted as stale-failed on teardown.
    StreamState finished(20U, QuicStreamType::UNI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    finished.mark_registered();
    finished.on_local_fin();
    EXPECT_FALSE(finished.on_connection_teardown(0x1U, /*mark_stale_failed=*/true));
    EXPECT_EQ(finished.lifecycle(), StreamLifecycle::ACTIVE);
    EXPECT_EQ(finished.binding(), ConnectionBinding::DETACHED);
}

TEST(QuicStreamStateTest, CheckActiveState_DetectsDirectionalHalfCloseAndRemoteResetIndependently) {
    StreamState fin_state(24U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    EXPECT_FALSE(fin_state.check_active_state(StreamDirection::READ, /*conn_ok=*/true, /*has_ssl=*/true).has_value());
    EXPECT_FALSE(fin_state.check_active_state(StreamDirection::WRITE, /*conn_ok=*/true, /*has_ssl=*/true).has_value());

    fin_state.on_remote_fin();
    EXPECT_EQ(fin_state.check_active_state(StreamDirection::READ, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::END_OF_STREAM);
    EXPECT_FALSE(fin_state.check_active_state(StreamDirection::WRITE, /*conn_ok=*/true, /*has_ssl=*/true).has_value());

    fin_state.on_local_fin();
    EXPECT_EQ(fin_state.check_active_state(StreamDirection::WRITE, /*conn_ok=*/true, /*has_ssl=*/true)->code(),
              QuicStreamErrorCode::CLOSED);

    StreamState reset_state(28U, QuicStreamType::BIDI, /*is_local=*/true, WriteCancelPolicy::RETRY_SAFE);
    reset_state.on_remote_write_reset(0x55U);
    EXPECT_FALSE(reset_state.check_active_state(StreamDirection::READ, /*conn_ok=*/true, /*has_ssl=*/true).has_value());
    const auto write_err = reset_state.check_active_state(StreamDirection::WRITE, /*conn_ok=*/true, /*has_ssl=*/true);
    ASSERT_TRUE(write_err.has_value());
    EXPECT_EQ(write_err->code(), QuicStreamErrorCode::STREAM_RESET);
    EXPECT_EQ(write_err->app_error_code(), 0x55U);

    reset_state.on_remote_read_reset(0x66U);
    const auto read_err = reset_state.check_active_state(StreamDirection::READ, /*conn_ok=*/true, /*has_ssl=*/true);
    ASSERT_TRUE(read_err.has_value());
    EXPECT_EQ(read_err->code(), QuicStreamErrorCode::STREAM_RESET);
    EXPECT_EQ(read_err->app_error_code(), 0x66U);
}

}  // namespace

#endif  // YADDNSC_HAS_QUIC
