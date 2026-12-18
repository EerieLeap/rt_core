#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <zephyr/drivers/can/can_fake.h>
#include <zephyr/ztest.h>

#include "canbus_test_support.h"

using namespace canbus_test;

using eerie_leap::subsys::canbus::CanId;
using eerie_leap::subsys::threading::ServiceState;

DEFINE_FFF_GLOBALS;

ZTEST_SUITE(canbus, NULL, NULL, ResetLoopbackDevice, NULL, NULL);

ZTEST(canbus, test_lifecycle_transitions) {
    Canbus canbus(MakeConfig());

    zassert_equal(canbus.GetState(), ServiceState::STOPPED);
    zassert_true(canbus.Initialize());
    zassert_equal(canbus.GetState(), ServiceState::STOPPED);

    zassert_true(canbus.Start());
    zassert_equal(canbus.GetState(), ServiceState::RUNNING);
    zassert_true(canbus.Start(), "Start() must be idempotent");

    zassert_true(canbus.Stop());
    zassert_equal(canbus.GetState(), ServiceState::STOPPED);
    zassert_true(canbus.Stop(), "Stop() must be idempotent");
}

ZTEST(canbus, test_start_requires_initialize) {
    Canbus canbus(MakeConfig());

    zassert_false(canbus.Start(), "Start() must fail before Initialize()");
    zassert_equal(canbus.GetState(), ServiceState::STOPPED);
}

ZTEST(canbus, test_unsupported_bitrate_is_rejected) {
    Canbus canbus(MakeConfig(CanbusType::CLASSICAL_CAN, 500000));

    zassert_false(canbus.Configure(MakeConfig(CanbusType::CLASSICAL_CAN, 123456)));
}

ZTEST(canbus, test_canfd_4mbps_at_20mhz_uses_80_percent_sample_point) {
    static can_timing applied{};
    fake_can_get_capabilities_fake.custom_fake = [](const device*, can_mode_t* modes) {
        *modes = CAN_MODE_FD;
        return 0;
    };
    fake_can_get_core_clock_fake.custom_fake = [](const device*, uint32_t* rate) {
        *rate = 20000000;
        return 0;
    };
    fake_can_set_timing_data_fake.custom_fake = [](const device*, const can_timing* timing) {
        applied = *timing;
        return 0;
    };
    Canbus canbus(CanbusConfig(DEVICE_DT_GET(DT_NODELABEL(fake_can)), CanbusType::CANFD, 1000000, 4000000));

    zassert_true(canbus.Initialize());
    zassert_equal(fake_can_set_timing_data_fake.call_count, 1);
    zassert_equal(applied.prescaler, 1);
    zassert_equal(applied.prop_seg + applied.phase_seg1, 3);
    zassert_equal(applied.phase_seg2, 1);
}

ZTEST(canbus, test_configure_rolls_back_on_failure) {
    Canbus canbus(MakeConfig(CanbusType::CLASSICAL_CAN, 500000));
    zassert_true(canbus.Initialize());

    zassert_false(canbus.Configure(MakeConfig(CanbusType::CLASSICAL_CAN, 7)));
    zassert_equal(canbus.GetDetectedBitrate(), 500000, "Failed Configure() must not clobber the live config");

    // Fail after setting the new device's mode but before its bitrate is ready.
    fake_can_set_timing_fake.return_val = -EIO;
    zassert_false(
        canbus.Configure(CanbusConfig(DEVICE_DT_GET(DT_NODELABEL(fake_can)), CanbusType::CLASSICAL_CAN, 250000))
    );
    zassert_true(canbus.IsBitrateDetected());
    zassert_equal(canbus.GetConfig().canbus_dev, LoopbackDevice());
}

ZTEST(canbus, test_fixed_bitrate_before_start_installs_deferred_handlers) {
    FrameCollector collector;
    Canbus canbus(MakeConfig(CanbusType::CLASSICAL_CAN, 0));
    zassert_true(canbus.Initialize());
    const CanId id = CanId::Standard(0x123);
    zassert_true(canbus.RegisterFrameReceivedHandler(id, [&](const CanFrame& frame) {
        collector.Collect(frame);
    }) > 0);

    zassert_true(canbus.Configure(MakeConfig()));
    zassert_true(canbus.Start());
    zassert_ok(canbus.SendFrame(id, std::array<uint8_t, 1>{ 1 }));
    zassert_true(collector.Wait());
}

ZTEST(canbus, test_failed_reconfiguration_preserves_the_previous_bus_and_handlers) {
    FrameCollector collector;
    Canbus canbus(MakeConfig());
    zassert_true(canbus.Initialize());
    const CanId id = CanId::Standard(0x123);
    zassert_true(canbus.RegisterFrameReceivedHandler(id, [&](const CanFrame& frame) {
        collector.Collect(frame);
    }) > 0);

    // The loopback controller is already started even though the service is still stopped.
    zassert_false(canbus.Configure(MakeConfig(CanbusType::CLASSICAL_CAN, 250000)));
    zassert_true(canbus.Start());
    zassert_ok(canbus.SendFrame(id, std::array<uint8_t, 1>{ 1 }));
    zassert_true(collector.Wait(), "The existing handler must still receive on the original device");
}

ZTEST(canbus, test_register_handler_returns_positive_id) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    const int first = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x100), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    const int second = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x100), [&](const CanFrame& f) {
        collector.Collect(f);
    });

    zassert_true(first > 0, "Handler ids must be strictly positive");
    zassert_true(second > 0);
    zassert_not_equal(first, second, "Handler ids must be unique");

    zassert_true(canbus->RemoveFrameReceivedHandler(first));
    zassert_true(canbus->RemoveFrameReceivedHandler(second));
}

ZTEST(canbus, test_register_handler_before_initialize_fails) {
    Canbus canbus(MakeConfig());

    const int result = canbus.RegisterFrameReceivedHandler(CanId::Standard(0x100), [](const CanFrame&) {});

    zassert_equal(result, Canbus::ERR_NOT_INITIALIZED);
}

ZTEST(canbus, test_register_empty_handler_fails) {
    auto canbus = MakeRunningCanbus();

    const int result = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x100), nullptr);

    zassert_equal(result, Canbus::ERR_INVALID_ARGUMENT);
}

ZTEST(canbus, test_handler_limit_is_enforced) {
    auto canbus = MakeRunningCanbus();

    std::vector<int> ids;
    for(int i = 0; i < 8; i++) {
        const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x200), [](const CanFrame&) {});
        zassert_true(id > 0, "Handler %d should have been accepted", i);
        ids.push_back(id);
    }

    zassert_equal(
        canbus->RegisterFrameReceivedHandler(CanId::Standard(0x200), [](const CanFrame&) {}),
        Canbus::ERR_TOO_MANY_HANDLERS
    );

    for(const int id : ids)
        zassert_true(canbus->RemoveFrameReceivedHandler(id));
}

ZTEST(canbus, test_remove_handler_contract) {
    auto canbus = MakeRunningCanbus();

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x300), [](const CanFrame&) {});
    zassert_true(id > 0);

    zassert_false(canbus->RemoveFrameReceivedHandler(id + 100), "Unknown handler id must fail");
    zassert_true(canbus->RemoveFrameReceivedHandler(id));
    zassert_false(canbus->RemoveFrameReceivedHandler(id), "Double removal must fail");
}

ZTEST(canbus, test_remove_handler_before_initialize_fails) {
    Canbus canbus(MakeConfig());

    zassert_false(canbus.RemoveFrameReceivedHandler(1));
}

ZTEST(canbus, test_send_and_receive_round_trip) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x321), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0);

    std::array<uint8_t, 8> payload = { 1, 2, 3, 4, 5, 6, 7, 8 };
    zassert_ok(canbus->SendFrame(CanId::Standard(0x321), payload));

    zassert_true(collector.Wait(), "Frame was not delivered");
    zassert_equal(collector.Count(), 1);

    CanFrame received = collector.At(0);
    zassert_equal(received.id, 0x321);
    zassert_false(received.is_extended);
    zassert_equal(received.data.size(), 8);
    for(size_t i = 0; i < payload.size(); i++)
        zassert_equal(received.data[i], payload[i]);
}

ZTEST(canbus, test_extended_id_round_trip) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    const CanId extended_id = CanId::Extended(0x18FF1234);

    const int id = canbus->RegisterFrameReceivedHandler(extended_id, [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0, "Extended ids must be accepted");

    std::array<uint8_t, 4> payload = { 0xDE, 0xAD, 0xBE, 0xEF };
    zassert_ok(canbus->SendFrame(extended_id, payload));

    zassert_true(collector.Wait(), "Extended frame was not delivered");

    CanFrame received = collector.At(0);
    zassert_equal(received.id, extended_id.id);
    zassert_true(received.is_extended);
    zassert_equal(received.data.size(), 4);
    zassert_equal(received.data[0], 0xDE);
}

ZTEST(canbus, test_extended_id_filter_does_not_alias_lower_bits) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    // 0x18FF1234 and 0x1CFF1234 share their low 11 bits.
    const int id = canbus->RegisterFrameReceivedHandler(CanId::Extended(0x18FF1234), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0);

    std::array<uint8_t, 1> payload = { 0x01 };
    zassert_ok(canbus->SendFrame(CanId::Extended(0x1CFF1234), payload));

    zassert_false(collector.Wait(200), "A different extended id must not match the filter");
}

ZTEST(canbus, test_oversized_payload_is_rejected) {
    auto canbus = MakeRunningCanbus(CanbusType::CLASSICAL_CAN);

    std::vector<uint8_t> payload(64, 0xAA);

    zassert_equal(
        canbus->SendFrame(CanId::Standard(0x100), payload), -EINVAL,
        "Classical CAN must reject payloads longer than 8 bytes"
    );
}

ZTEST(canbus, test_huge_payload_is_rejected) {
    auto canbus = MakeRunningCanbus(CanbusType::CANFD);

    std::vector<uint8_t> payload(512, 0xAA);

    zassert_equal(
        canbus->SendFrame(CanId::Standard(0x100), payload), -EINVAL, "Payloads beyond the CAN FD limit must be rejected"
    );
}

ZTEST(canbus, test_send_before_start_is_rejected) {
    Canbus canbus(MakeConfig());
    zassert_true(canbus.Initialize());

    std::array<uint8_t, 1> payload = { 0x01 };

    zassert_equal(
        canbus.SendFrame(CanId::Standard(0x100), payload), -ENETDOWN, "SendFrame() must fail while not RUNNING"
    );
}

ZTEST(canbus, test_canfd_payload_round_trip) {
    auto canbus = MakeRunningCanbus(CanbusType::CANFD, 500000);
    FrameCollector collector;

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x123), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0);

    std::vector<uint8_t> payload(32, 0x77);
    zassert_ok(canbus->SendFrame(CanId::Standard(0x123), payload));

    zassert_true(collector.Wait(), "CAN FD frame was not delivered");

    CanFrame received = collector.At(0);
    zassert_true(received.is_can_fd);
    zassert_equal(received.data.size(), 32);
    zassert_equal(received.data[31], 0x77);
}

ZTEST(canbus, test_all_handlers_for_an_id_are_invoked) {
    auto canbus = MakeRunningCanbus();
    FrameCollector first;
    FrameCollector second;

    zassert_true(canbus->RegisterFrameReceivedHandler(CanId::Standard(0x400), [&](const CanFrame& f) {
        first.Collect(f);
    }) > 0);
    zassert_true(canbus->RegisterFrameReceivedHandler(CanId::Standard(0x400), [&](const CanFrame& f) {
        second.Collect(f);
    }) > 0);

    std::array<uint8_t, 2> payload = { 0x10, 0x20 };
    zassert_ok(canbus->SendFrame(CanId::Standard(0x400), payload));

    zassert_true(first.Wait(), "First handler was not invoked");
    zassert_true(second.Wait(), "Second handler was not invoked");
}

ZTEST(canbus, test_removed_handler_stops_receiving) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x500), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0);
    zassert_true(canbus->RemoveFrameReceivedHandler(id));

    std::array<uint8_t, 1> payload = { 0x01 };
    zassert_ok(canbus->SendFrame(CanId::Standard(0x500), payload));

    zassert_false(collector.Wait(200), "A removed handler must not be invoked");
}

ZTEST(canbus, test_handler_may_unregister_itself_during_dispatch) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    int id = 0;
    id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x600), [&](const CanFrame& frame) {
        collector.Collect(frame);
        canbus->RemoveFrameReceivedHandler(id);
    });
    zassert_true(id > 0);

    std::array<uint8_t, 1> payload = { 0x01 };
    zassert_ok(canbus->SendFrame(CanId::Standard(0x600), payload));
    zassert_true(collector.Wait());

    zassert_ok(canbus->SendFrame(CanId::Standard(0x600), payload));
    zassert_false(collector.Wait(200), "Handler should have removed itself");
}

ZTEST(canbus, test_unfiltered_ids_are_not_delivered) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    zassert_true(canbus->RegisterFrameReceivedHandler(CanId::Standard(0x700), [&](const CanFrame& f) {
        collector.Collect(f);
    }) > 0);

    std::array<uint8_t, 1> payload = { 0x01 };
    zassert_ok(canbus->SendFrame(CanId::Standard(0x701), payload));

    zassert_false(collector.Wait(200), "Only filtered ids may be delivered");
}

ZTEST(canbus, test_stop_clears_handlers_and_rx_state) {
    auto canbus = MakeRunningCanbus();
    FrameCollector collector;

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x108), [&](const CanFrame& f) {
        collector.Collect(f);
    });
    zassert_true(id > 0);

    zassert_true(canbus->Stop());

    zassert_false(canbus->IsBitrateDetected());
    zassert_equal(
        canbus->RegisterFrameReceivedHandler(CanId::Standard(0x108), [](const CanFrame&) {}),
        Canbus::ERR_NOT_INITIALIZED, "Stop() must leave the bus uninitialized"
    );
}

ZTEST(canbus, test_reconfigure_after_stop) {
    Canbus canbus(MakeConfig(CanbusType::CLASSICAL_CAN, 500000));

    zassert_true(canbus.Initialize());
    zassert_true(canbus.Start());
    zassert_true(canbus.Stop());

    zassert_true(canbus.Configure(MakeConfig(CanbusType::CLASSICAL_CAN, 250000)));
    zassert_true(canbus.Start());
    zassert_equal(canbus.GetDetectedBitrate(), 250000);

    FrameCollector collector;
    zassert_true(canbus.RegisterFrameReceivedHandler(CanId::Standard(0x109), [&](const CanFrame& f) {
        collector.Collect(f);
    }) > 0);

    std::array<uint8_t, 1> payload = { 0x42 };
    zassert_ok(canbus.SendFrame(CanId::Standard(0x109), payload));
    zassert_true(collector.Wait(), "Bus must work again after a reconfigure");

    zassert_true(canbus.Stop());
}

ZTEST(canbus, test_rx_drop_counter_starts_at_zero) {
    auto canbus = MakeRunningCanbus();

    zassert_equal(canbus->GetRxDroppedCount(), 0);
}

ZTEST(canbus, test_auto_detect_defers_filters_but_returns_valid_handler_id) {
    // Bitrate 0 selects auto detection; the loopback bus is silent so it never
    // completes, which is exactly the window where handler ids used to be lost.
    auto canbus = std::make_unique<Canbus>(MakeConfig(CanbusType::CLASSICAL_CAN, 0));

    zassert_true(canbus->Initialize());
    zassert_true(canbus->Start());
    zassert_false(canbus->IsBitrateDetected());

    const int id = canbus->RegisterFrameReceivedHandler(CanId::Standard(0x10A), [](const CanFrame&) {});
    zassert_true(id > 0, "A deferred handler must still return a usable id, got %d", id);
    zassert_true(canbus->RemoveFrameReceivedHandler(id), "The id returned during auto-detect must be removable");

    zassert_true(canbus->Stop());
}

ZTEST(canbus, test_destruction_while_running_is_safe) {
    FrameCollector collector;

    {
        auto canbus = MakeRunningCanbus();
        zassert_true(canbus->RegisterFrameReceivedHandler(CanId::Standard(0x10B), [&](const CanFrame& f) {
            collector.Collect(f);
        }) > 0);

        std::array<uint8_t, 1> payload = { 0x01 };
        zassert_ok(canbus->SendFrame(CanId::Standard(0x10B), payload));
        zassert_true(collector.Wait());
    }

    // The filter must be gone with the object; a fresh instance on the same
    // device proves the driver is not still holding the destroyed callback.
    auto replacement = MakeRunningCanbus();
    FrameCollector replacement_collector;

    zassert_true(replacement->RegisterFrameReceivedHandler(CanId::Standard(0x10B), [&](const CanFrame& f) {
        replacement_collector.Collect(f);
    }) > 0);

    std::array<uint8_t, 1> payload = { 0x02 };
    zassert_ok(replacement->SendFrame(CanId::Standard(0x10B), payload));

    zassert_true(replacement_collector.Wait());
    zassert_equal(collector.Count(), 1, "The destroyed instance must not receive anything");
}
