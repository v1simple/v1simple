#include "../support/ble_queue_alert_fixture.h"

void checkPublicationOrder(bool clearMiddle, bool longMiddle, bool drainBetween,
                           uint32_t firstMs, uint32_t stepMs, size_t shortPrefix = 14,
                           bool combineTail = false) {
    setUp();
    const auto first = makeAlertFrame(1, 1, 24150, 0x24, 0x80);
    auto middle = clearMiddle ? makeAlertFrame(0, 0, 0, 0, 0) : first;
    const auto latest = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
    std::vector<uint16_t> publications;
    parser.setAlertTableObserver([](const AlertData* alerts, size_t count, uint8_t,
                                    uint32_t, void* context) {
        static_cast<std::vector<uint16_t>*>(context)->push_back(count ? alerts[0].frequency : 0);
    }, &publications);
    uint32_t sequence = 1;
    const auto send = [&](const uint8_t* data, size_t length, uint16_t characteristic, uint32_t at) {
        TEST_ASSERT_TRUE(queue.tryOnNotify(data, length, characteristic, kSession, at, sequence++));
        if (drainBetween) queue.process();
    };
    send(first.data(), shortPrefix, kCharacteristic, firstMs);
    if (longMiddle) middle.insert(middle.begin(), 0x11);
    send(middle.data(), middle.size(), longMiddle ? 0xB4E0 : kCharacteristic, firstMs + stepMs);
    if (shortPrefix < first.size()) {
        std::vector<uint8_t> tail(first.begin() + shortPrefix, first.end());
        if (combineTail) tail.insert(tail.end(), latest.begin(), latest.end());
        send(tail.data(), tail.size(), kCharacteristic, firstMs + 2u * stepMs);
    }
    if (!combineTail) send(latest.data(), latest.size(), kCharacteristic, firstMs + 2u * stepMs);
    queue.process();
    queue.process(); // A later drain must not restore the older table or clear.
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    TEST_ASSERT_EQUAL_UINT32(3, publications.size());
    TEST_ASSERT_EQUAL_UINT16(24150, publications[0]);
    TEST_ASSERT_EQUAL_UINT16(clearMiddle ? 0 : 24150, publications[1]);
    TEST_ASSERT_EQUAL_UINT16(34700, publications[2]);
    TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(34700, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(firstMs + 2u * stepMs, 0));
    TEST_ASSERT_EQUAL_INT(3, power.onV1DataReceivedCalls);
    tearDown();
}

void test_split_alert_cannot_reopen_a_newer_clear_or_erase_a_newer_alert() {
    for (bool delayedClear : {false, true}) {
        for (const uint32_t start : {100u, UINT32_MAX}) {
            setUp();
            const auto alert = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
            const auto clear = makeAlertFrame(0, 0, 0, 0, 0);
            const auto& delayed = delayedClear ? clear : alert;
            const auto& latest = delayedClear ? alert : clear;
            std::vector<uint8_t> head{0x12}, tail{0x22};
            head.insert(head.end(), delayed.begin(), delayed.begin() + 7);
            tail.insert(tail.end(), delayed.begin() + 7, delayed.end());
            TEST_ASSERT_TRUE(queue.tryOnNotify(head.data(), head.size(), 0xB4E0, kSession, start, start));
            queue.process();
            const uint32_t next = start == UINT32_MAX ? 1u : start + 1u;
            deliver(latest, next, start);
            const auto revision = parser.alertTableRevision();
            TEST_ASSERT_TRUE(queue.tryOnNotify(tail.data(), tail.size(), 0xB4E0, kSession, start + 1, next + 1));
            queue.process();
            TEST_ASSERT_EQUAL_UINT32(delayedClear ? 1 : 0, parser.getAlertCount());
            TEST_ASSERT_EQUAL_UINT32(revision, parser.alertTableRevision());
            TEST_ASSERT_TRUE(parser.hasFreshAlertTable(start, 0));
            deliver(delayed, next + 2, start + 2);
            TEST_ASSERT_EQUAL_UINT32(delayedClear ? 0 : 1, parser.getAlertCount());
            tearDown();
        }
    }
}

void test_delayed_clear_retires_only_rows_before_its_first_fragment() {
    for (const uint32_t start : {100u, UINT32_MAX}) {
        setUp();
        const auto clear = makeAlertFrame(0, 0, 0, 0, 0);
        const auto first = makeAlertFrame(1, 3, 24150, 0x24, 0x80);
        const auto second = makeAlertFrame(2, 3, 34700, 0x22, 0);
        deliver(makeAlertFrame(3, 3, 10525, 0xA8, 0), start - 1, 100);
        std::vector<uint8_t> head{0x12}, tail{0x22};
        head.insert(head.end(), clear.begin(), clear.begin() + 7);
        tail.insert(tail.end(), clear.begin() + 7, clear.end());
        TEST_ASSERT_TRUE(queue.tryOnNotify(head.data(), head.size(), 0xB4E0, kSession, 101, start));
        queue.process();
        const uint32_t next = start == UINT32_MAX ? 1u : start + 1u;
        deliver(first, next, 101);
        TEST_ASSERT_TRUE(queue.tryOnNotify(tail.data(), tail.size(), 0xB4E0, kSession, 102, next + 1));
        queue.process();
        TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
        deliver(second, next + 2, 103);
        TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount()); // The pre-clear third row expired.
        deliver(makeAlertFrame(3, 3, 33800, 0x22, 0), next + 3, 104);
        TEST_ASSERT_EQUAL_UINT32(3, parser.getAlertCount());
        TEST_ASSERT_EQUAL_UINT16(24150, parser.getAllAlerts()[0].frequency);
        TEST_ASSERT_EQUAL_UINT16(34700, parser.getAllAlerts()[1].frequency);
        TEST_ASSERT_EQUAL_UINT16(33800, parser.getAllAlerts()[2].frequency);
        tearDown();
    }
}

void test_completed_long_clear_cannot_overtake_newer_short_alert() {
    for (const uint32_t firstMs : {uint32_t{100}, UINT32_MAX - 1u}) {
        for (const uint32_t stepMs : {uint32_t{0}, uint32_t{1}}) {
            checkPublicationOrder(true, true, false, firstMs, stepMs);
        }
    }
}

void test_completed_long_row_cannot_overtake_newer_short_alert() {
    for (const uint32_t firstMs : {uint32_t{100}, UINT32_MAX - 1u}) {
        for (const uint32_t stepMs : {uint32_t{0}, uint32_t{1}}) {
            checkPublicationOrder(false, true, false, firstMs, stepMs);
        }
    }
}

void test_publication_order_controls_all_short_and_drain_between() {
    for (const bool clearMiddle : {false, true}) {
        checkPublicationOrder(clearMiddle, false, false, 100, 1);
        checkPublicationOrder(clearMiddle, true, true, 100, 1);
    }
}

void test_held_long_waits_only_for_the_older_short_frame() {
    for (const bool clearMiddle : {false, true}) {
        for (const size_t prefix : {size_t{1}, size_t{3}, size_t{8}, size_t{13}}) {
            for (const bool combineTail : {false, true}) {
                checkPublicationOrder(clearMiddle, true, false, 100, 1, prefix, combineTail);
            }
        }
    }
}

void checkAlertCountTransition(bool orphanOldRow, bool longCharacteristic,
                               bool checksummed, uint8_t destination) {
    setUp();
    struct Publication {
        size_t count;
        uint32_t priorityFrequency;
        uint32_t receivedAtMs;
    };
    std::vector<Publication> publications;
    parser.setAlertTableObserver([](const AlertData* alerts, size_t count, uint8_t priorityIndex,
                                    uint32_t at, void* context) {
        auto& observed = *static_cast<std::vector<Publication>*>(context);
        observed.push_back({count, alerts[priorityIndex].frequency, at});
    }, &publications);

    uint32_t ingress = 0;
    const auto sendRow = [&](uint8_t index, uint8_t count, uint16_t frequency,
                             uint8_t bandArrow, uint8_t aux0, uint32_t at) {
        auto frame = makeAlertFrame(index, count, frequency, bandArrow, aux0);
        frame[1] = destination;
        if (checksummed) {
            uint8_t checksum = 0;
            for (size_t i = 0; i + 2 < frame.size(); ++i) {
                checksum = static_cast<uint8_t>(checksum + frame[i]);
            }
            frame[frame.size() - 2] = checksum;
        } else {
            frame[2] = 0xE9;
            --frame[4];
            frame.erase(frame.end() - 2);
        }
        if (longCharacteristic) frame.insert(frame.begin(), 0x11);
        TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data(), frame.size(),
                                          longCharacteristic ? 0xB4E0 : kCharacteristic,
                                          kSession, at, ++ingress));
        queue.process();
    };

    if (orphanOldRow) {
        // Subscription begins at the last row of a two-alert table.
        sendRow(2, 2, 24150, 0x24, 0x80, 100);
        TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
        TEST_ASSERT_EQUAL_UINT32(0, publications.size());
        TEST_ASSERT_FALSE(parser.hasFreshAlertTable(100));
    }

    // A complete smaller table establishes that the old K alert is gone.
    sendRow(1, 1, 34700, 0x22, 0x80, 110);
    TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(34700, parser.getPriorityAlert().frequency);
    TEST_ASSERT_EQUAL_UINT32(1, publications.size());
    TEST_ASSERT_EQUAL_UINT32(1, publications[0].count);
    TEST_ASSERT_EQUAL_UINT16(34700, publications[0].priorityFrequency);
    TEST_ASSERT_EQUAL_UINT32(110, publications[0].receivedAtMs);

    // Before the new second row arrives, the previous complete snapshot stays
    // authoritative. The orphan must not complete this table or renew its age.
    sendRow(1, 2, 35500, 0x22, 0x00, 120);
    TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(34700, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_EQUAL_UINT16(34700, parser.getPriorityAlert().frequency);
    TEST_ASSERT_EQUAL_UINT32(1, publications.size());
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(110, 0));
    TEST_ASSERT_FALSE(parser.hasFreshAlertTable(120, 0));

    sendRow(2, 2, 33800, 0x22, 0x80, 130);
    queue.process(); // A later drain must not republish an obsolete table.
    TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(35500, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_EQUAL_UINT16(33800, parser.getAllAlerts()[1].frequency);
    TEST_ASSERT_EQUAL_UINT16(33800, parser.getPriorityAlert().frequency);
    TEST_ASSERT_EQUAL_UINT32(2, publications.size());
    TEST_ASSERT_EQUAL_UINT32(2, publications[1].count);
    TEST_ASSERT_EQUAL_UINT16(33800, publications[1].priorityFrequency);
    TEST_ASSERT_EQUAL_UINT32(130, publications[1].receivedAtMs);
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(130, 0));
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    tearDown();
}

void test_complete_table_retires_orphan_rows_from_other_counts() {
    for (const bool longCharacteristic : {false, true}) {
        for (const bool checksummed : {false, true}) {
            for (const uint8_t destination : {uint8_t{0xD6}, uint8_t{0xD8}}) {
                checkAlertCountTransition(true, longCharacteristic, checksummed, destination);
            }
        }
    }
}

void test_complete_count_transition_without_orphan_publishes_only_complete_tables() {
    for (const bool longCharacteristic : {false, true}) {
        checkAlertCountTransition(false, longCharacteristic, true, 0xD8);
    }
}

void test_queue_gap_prevents_cross_cycle_alert_table_publication() {
    const auto oldRow1 = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
    const auto freshRow2 = makeAlertFrame(2, 2, 34700, 0x22, 0x00);
    const auto freshRow1 = makeAlertFrame(1, 2, 24200, 0x24, 0x80);

    deliver(oldRow1, 1, 100);
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());

    // Sequence 2 is absent. The queue marks the boundary before sequence 3 is
    // parsed, so row 2 cannot complete a table with row 1 from before the gap.
    deliver(freshRow2, 3, 101);
    deliver(freshRow1, 4, 102);
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());

    deliver(freshRow2, 5, 103);
    TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(24200, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_EQUAL_UINT16(34700, parser.getAllAlerts()[1].frequency);
}

void test_batched_alert_rows_keep_their_arrival_age() {
    for (const uint16_t characteristic : {uint16_t{0xB2CE}, uint16_t{0xB4E0}}) {
        for (const uint32_t firstMs : {uint32_t{100}, UINT32_MAX - 50u}) {
            for (const uint32_t gapMs : {uint32_t{100}, uint32_t{1900}}) {
                setUp();
                auto first = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
                auto second = makeAlertFrame(2, 2, 34700, 0x22, 0x00);
                if (characteristic == 0xB4E0) {
                    first.insert(first.begin(), 0x11);
                    second.insert(second.begin(), 0x11);
                }
                const uint32_t secondMs = firstMs + gapMs;
                TEST_ASSERT_TRUE(queue.tryOnNotify(first.data(), first.size(), characteristic,
                                                  kSession, firstMs, 1));
                TEST_ASSERT_TRUE(queue.tryOnNotify(second.data(), second.size(), characteristic,
                                                  kSession, secondMs, 2));
                queue.process();
                queue.process(); // A complete long frame can remain owned until the first drains.
                TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
                if (gapMs == 100) {
                    TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
                    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(secondMs));
                } else {
                    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
                    TEST_ASSERT_FALSE(parser.hasFreshAlertTable(secondMs));
                }
                tearDown();
            }
        }
    }
}

void test_delayed_partial_alert_frame_keeps_its_first_arrival_age() {
    const auto first = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
    const auto second = makeAlertFrame(2, 2, 34700, 0x22, 0x00);
    TEST_ASSERT_TRUE(queue.tryOnNotify(first.data(), 8, kCharacteristic, kSession, 100, 1));
    queue.process();
    TEST_ASSERT_TRUE(queue.tryOnNotify(first.data() + 8, first.size() - 8,
                                      kCharacteristic, kSession, 2000, 2));
    TEST_ASSERT_TRUE(queue.tryOnNotify(second.data(), second.size(),
                                      kCharacteristic, kSession, 2000, 3));
    queue.process();
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
    TEST_ASSERT_FALSE(parser.hasFreshAlertTable(2000));
}

void test_held_long_row_completes_older_table_before_short_refresh() {
    for (const uint32_t firstMs : {uint32_t{100}, UINT32_MAX - 1u}) {
        setUp();
        const auto first = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
        auto second = makeAlertFrame(2, 2, 34700, 0x22, 0x00);
        second.insert(second.begin(), 0x11);
        TEST_ASSERT_TRUE(queue.tryOnNotify(first.data(), 8, kCharacteristic, kSession, firstMs, 1));
        TEST_ASSERT_TRUE(queue.tryOnNotify(second.data(), second.size(), 0xB4E0,
                                          kSession, firstMs + 1u, 2));
        TEST_ASSERT_TRUE(queue.tryOnNotify(first.data() + 8, first.size() - 8,
                                          kCharacteristic, kSession, firstMs + 2u, 3));
        TEST_ASSERT_TRUE(queue.tryOnNotify(first.data(), first.size(), kCharacteristic,
                                          kSession, firstMs + 3u, 4));
        queue.process();
        queue.process();
        TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
        TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
        // Row 2 completes the older table before the later row 1 refresh.
        // An incomplete next table must not renew that publication's age.
        TEST_ASSERT_TRUE(parser.hasFreshAlertTable(firstMs + 1u, 0));
        TEST_ASSERT_FALSE(parser.hasFreshAlertTable(firstMs + 3u, 0));
        tearDown();
    }
}

void test_held_long_row_does_not_overwrite_a_newer_short_copy() {
    const auto oldFirst = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
    const auto newFirst = makeAlertFrame(1, 2, 24200, 0x24, 0x80);
    const auto second = makeAlertFrame(2, 2, 34700, 0x22, 0x00);
    auto heldFirst = oldFirst;
    heldFirst.insert(heldFirst.begin(), 0x11);
    TEST_ASSERT_TRUE(queue.tryOnNotify(oldFirst.data(), 8, kCharacteristic, kSession, 100, 1));
    TEST_ASSERT_TRUE(queue.tryOnNotify(heldFirst.data(), heldFirst.size(), 0xB4E0, kSession, 101, 2));
    TEST_ASSERT_TRUE(queue.tryOnNotify(oldFirst.data() + 8, oldFirst.size() - 8,
                                      kCharacteristic, kSession, 102, 3));
    TEST_ASSERT_TRUE(queue.tryOnNotify(newFirst.data(), newFirst.size(), kCharacteristic, kSession, 103, 4));
    queue.process();
    queue.process();
    TEST_ASSERT_TRUE(queue.tryOnNotify(second.data(), second.size(), kCharacteristic, kSession, 104, 5));
    queue.process();
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(24200, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(104, 0));
}

void test_two_long_frames_behind_partial_short_recover_without_losing_complete_alerts() {
    for (const size_t prefixBytes : {size_t{1}, size_t{8}, size_t{13}}) {
        for (const uint32_t firstMs : {uint32_t{100}, UINT32_MAX - 1u}) {
            setUp();
            uint32_t lastPublicationMs = 0;
            parser.setAlertTableObserver([](const AlertData*, size_t, uint8_t, uint32_t at, void* context) {
                *static_cast<uint32_t*>(context) = at;
            }, &lastPublicationMs);
            const auto shortFrame = makeAlertFrame(1, 1, 24150, 0x24, 0x80);
            auto longFirst = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
            auto longSecond = makeAlertFrame(1, 1, 35500, 0x22, 0x80);
            longFirst.insert(longFirst.begin(), 0x11);
            longSecond.insert(longSecond.begin(), 0x11);

            // The second long notification blocks the short tail needed by
            // the older incomplete frame. Recovery may discard that candidate,
            // but both independently complete long frames must reach the parser.
            TEST_ASSERT_TRUE(queue.tryOnNotify(shortFrame.data(), prefixBytes, kCharacteristic,
                                              kSession, firstMs, 1));
            TEST_ASSERT_TRUE(queue.tryOnNotify(longFirst.data(), longFirst.size(), 0xB4E0,
                                              kSession, firstMs + 1u, 2));
            TEST_ASSERT_TRUE(queue.tryOnNotify(longSecond.data(), longSecond.size(), 0xB4E0,
                                              kSession, firstMs + 2u, 3));
            TEST_ASSERT_TRUE(queue.tryOnNotify(shortFrame.data() + prefixBytes,
                                              shortFrame.size() - prefixBytes, kCharacteristic,
                                              kSession, firstMs + 3u, 4));
            for (uint32_t pass = 0; pass < 10; ++pass) {
                mockMillis = firstMs + 100u + pass;
                queue.process();
            }

            TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(queue.queueHandle_));
            TEST_ASSERT_FALSE(queue.longRxComplete());
            TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::inputDrops());
            TEST_ASSERT_EQUAL_INT(2, power.onV1DataReceivedCalls);
            TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
            TEST_ASSERT_EQUAL_UINT16(35500, parser.getAllAlerts()[0].frequency);
            TEST_ASSERT_EQUAL_UINT32(firstMs + 2u, lastPublicationMs);
            // The abandoned short tail follows both long publications. Its
            // discontinuity keeps the display, but withdraws audio eligibility
            // until the next clean table; it cannot renew the older table.
            TEST_ASSERT_FALSE(parser.hasFreshAlertTable(firstMs + 2u, 0));
            TEST_ASSERT_FALSE(parser.hasFreshAlertTable(firstMs + 3u, 0));

            mockMillis = firstMs + 200u;
            deliver(shortFrame, 5, static_cast<uint32_t>(mockMillis));
            TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(queue.queueHandle_));
            TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::inputDrops());
            TEST_ASSERT_EQUAL_INT(3, power.onV1DataReceivedCalls);
            TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
            TEST_ASSERT_EQUAL_UINT16(24150, parser.getAllAlerts()[0].frequency);
            TEST_ASSERT_TRUE(parser.hasFreshAlertTable(static_cast<uint32_t>(mockMillis), 0));
            tearDown();
        }
    }
}

void test_spec_busy_broadcast_reaches_request_owner_but_targeted_busy_does_not() {
    // ESP 3.016 p40 and p11: one pending ID, General Broadcast D8.
    // Fixed wire vectors include independently summed checksums.
    const std::vector<uint8_t> broadcast{0xAA, 0xD8, 0xEA, 0x66, 0x02, 0x19, 0xED, 0xAB};
    const std::vector<uint8_t> targeted{0xAA, 0xD6, 0xEA, 0x66, 0x02, 0x19, 0xEB, 0xAB};
    deliver(targeted, 1, 100);
    TEST_ASSERT_EQUAL_INT(0, client.onV1BusyCalls);
    TEST_ASSERT_FALSE(queue.consumeParsedFlag());

    deliver(broadcast, 2, 101);
    TEST_ASSERT_EQUAL_INT(1, client.onV1BusyCalls);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    TEST_ASSERT_EQUAL_UINT(1, client.lastBusyPacketIds.size());
    TEST_ASSERT_EQUAL_HEX8(PACKET_ID_REQ_MAX_SWEEP_INDEX, client.lastBusyPacketIds[0]);
}

void test_older_gen2_targeted_alerts_and_current_broadcasts_reach_the_alert_table() {
    // ESP 3.016 p37 note 2 and p54: respAlertData changed from requester
    // destination D6 to General Broadcast D8 at V1 version 4.1031.
    // Fixed wire vectors use independently summed checksums. Row 1/1 is a
    // 34,700 MHz Ka priority ahead; the all-zero row clears the table.
    const std::vector<uint8_t> version41030{0xAA, 0xD6, 0xEA, 0x02, 0x08,
                                           'v', '4', '.', '1', '0', '3', '0', 0x10, 0xAB};
    const std::vector<uint8_t> targeted{0xAA, 0xD6, 0xEA, 0x43, 0x08,
                                       0x11, 0x87, 0x8C, 0xB0, 0, 0x22, 0x80, 0x2B, 0xAB};
    const std::vector<uint8_t> clearTargeted{0xAA, 0xD6, 0xEA, 0x43, 0x08,
                                            0, 0, 0, 0, 0, 0, 0, 0xB5, 0xAB};
    const std::vector<uint8_t> broadcast{0xAA, 0xD8, 0xEA, 0x43, 0x08,
                                        0x11, 0x87, 0x8C, 0xB0, 0, 0x22, 0x80, 0x2D, 0xAB};
    deliver(version41030, 1, 100);
    TEST_ASSERT_EQUAL_UINT32(41030, parser.getDisplayState().v1FirmwareVersion);
    queue.consumeParsedFlag();
    deliver(targeted, 2, 101);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    TEST_ASSERT_EQUAL(BAND_KA, priority.band);
    TEST_ASSERT_EQUAL(DIR_FRONT, priority.direction);
    deliver(clearTargeted, 3, 102);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());

    auto version41031 = version41030;
    version41031[11] = '1';
    ++version41031[12];
    deliver(version41031, 4, 103);
    TEST_ASSERT_EQUAL_UINT32(41031, parser.getDisplayState().v1FirmwareVersion);
    deliver(broadcast, 5, 104);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
}

void test_targeted_alerts_do_not_wait_for_firmware_version_discovery() {
    const std::vector<uint8_t> targeted{0xAA, 0xD6, 0xEA, 0x43, 0x08,
                                       0x11, 0x87, 0x8C, 0xB0, 0, 0x22, 0x80, 0x2B, 0xAB};
    TEST_ASSERT_FALSE(parser.getDisplayState().hasV1Version);
    deliver(targeted, 1, 100);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
}

void test_long_characteristic_alert_envelopes_reach_real_parser_and_clear() {
    // respAlertData normally arrives on B4E0. Its 14-byte EAh ESP frame fits
    // in one 19-byte long-characteristic chunk: prefix 0x11 = index 1/count 1.
    // Include that real envelope so the production long-RX assembly, framing,
    // parser and priority selector are exercised together, before discovery.
    const auto deliverLong = [](const std::vector<uint8_t>& notification,
                                uint32_t ingressSequence, uint32_t nowMs) {
        TEST_ASSERT_TRUE(queue.tryOnNotify(notification.data(), notification.size(),
                                          0xB4E0, kSession, nowMs, ingressSequence));
        queue.process();
        TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    };
    const std::vector<uint8_t> targeted{
        0x11, 0xAA, 0xD6, 0xEA, 0x43, 0x08,
        0x11, 0x87, 0x8C, 0xB0, 0, 0x22, 0x80, 0x2B, 0xAB};
    const std::vector<uint8_t> clearTargeted{
        0x11, 0xAA, 0xD6, 0xEA, 0x43, 0x08,
        0, 0, 0, 0, 0, 0, 0, 0xB5, 0xAB};
    const std::vector<uint8_t> broadcast{
        0x11, 0xAA, 0xD8, 0xEA, 0x43, 0x08,
        0x11, 0x87, 0x8C, 0xB0, 0, 0x22, 0x80, 0x2D, 0xAB};

    TEST_ASSERT_FALSE(parser.getDisplayState().hasV1Version);
    deliverLong(targeted, 1, 100);
    TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    TEST_ASSERT_EQUAL(BAND_KA, priority.band);
    TEST_ASSERT_EQUAL(DIR_FRONT, priority.direction);

    deliverLong(clearTargeted, 2, 101);
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
    TEST_ASSERT_FALSE(parser.getRenderablePriorityAlert(priority));

    deliverLong(broadcast, 3, 102);
    TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    TEST_ASSERT_EQUAL(BAND_KA, priority.band);
    TEST_ASSERT_EQUAL(DIR_FRONT, priority.direction);
}

void test_bad_alert_length_cannot_delay_the_next_valid_row() {
    for (uint8_t destination : {0xD6, 0xD8}) {
        for (uint8_t origin : {0xE9, 0xEA}) {
            auto good = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
            good[1] = destination;
            good[2] = origin;
            if (origin == 0xE9) {
                good.erase(good.end() - 2);
                good[4] = 7;
            } else {
                good[good.size() - 2] -= 0xD8 - destination;
            }
            // A truncated header can also put a real start at the length byte.
            setUp();
            deliver(std::vector<uint8_t>(good.begin(), good.begin() + 4), 1, 1000);
            deliver(good, 2, 1010);
            TEST_ASSERT_TRUE(queue.consumeParsedFlag());
            tearDown();
            for (unsigned length = 0; length <= 255; ++length) {
                if (length == good[4]) continue;
                for (size_t split = 1; split <= good.size(); ++split) {
                    setUp();
                    auto damaged = good;
                    damaged[4] = static_cast<uint8_t>(length);
                    deliver(damaged, 1, 1000);
                    TEST_ASSERT_FALSE(queue.consumeParsedFlag());
                    deliver(std::vector<uint8_t>(good.begin(), good.begin() + split), 2, 1010);
                    if (split < good.size()) {
                        TEST_ASSERT_FALSE(queue.consumeParsedFlag());
                        deliver(std::vector<uint8_t>(good.begin() + split, good.end()), 3, 1020);
                    }
                    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
                    AlertData priority;
                    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
                    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
                    tearDown();
                }
            }
        }
    }
}

void test_bad_alert_length_with_embedded_start_cannot_delay_ka() {
    // 24.234 GHz has a low byte of AA. It is data even when the length is damaged.
    auto damaged = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
    damaged[4] ^= 1;
    deliver(damaged, 1, 100);
    TEST_ASSERT_FALSE(queue.consumeParsedFlag());

    deliver(makeAlertFrame(1, 1, 34700, 0x22, 0x80), 2, 110);
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(110, 0));
}

void test_damaged_row_with_address_like_strengths_preserves_next_alert() {
    // The low frequency byte and both RSSI bytes can look like AA Dx Ex.
    // The priority bit then looks like a 128-byte payload length.
    // Row ten of ten adds a second AA at the first data byte.
    for (uint8_t row : {1, 10}) {
        for (bool checksum : {false, true}) {
            auto damaged = makeAlertFrame(row, row, 24234, 0x24, 0x80);
            damaged[8] = 0xD0;
            damaged[9] = 0xE0;
            if (checksum) {
                damaged[12] = static_cast<uint8_t>(damaged[12] - 0x90 + 0xD0 + 0xE0);
            } else {
                damaged[2] = 0xE9;
                damaged[4] = 7;
                damaged.erase(damaged.end() - 2);
            }
            damaged[4] ^= 1;
            const auto good = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
            for (size_t split = 1; split < damaged.size(); ++split) {
                for (bool indexed : {false, true}) {
                    setUp();
                    deliver(std::vector<uint8_t>(damaged.begin(), damaged.begin() + split), 1, 100);
                    deliver(std::vector<uint8_t>(damaged.begin() + split, damaged.end()), 2, 101);
                    TEST_ASSERT_FALSE(queue.consumeParsedFlag());
                    if (indexed) {
                        auto chunk = good;
                        chunk.insert(chunk.begin(), 0x11);
                        TEST_ASSERT_TRUE(queue.tryOnNotify(chunk.data(), chunk.size(), 0xB4E0, kSession, 110, 3));
                        queue.process();
                    } else {
                        deliver(good, 3, 110);
                    }
                    AlertData priority;
                    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
                    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
                    tearDown();
                }
            }
        }
    }
}

void test_bad_alert_trailer_with_address_like_strengths_cannot_delay_ka() {
    for (bool checksum : {false, true}) {
        auto damaged = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
        damaged[8] = 0xD0;
        damaged[9] = 0xE0;
        if (checksum) {
            damaged[12] = static_cast<uint8_t>(damaged[12] - 0x90 + 0xD0 + 0xE0);
        } else {
            damaged[2] = 0xE9;
            damaged[4] = 7;
            damaged.erase(damaged.end() - 2);
        }
        const auto good = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
        for (uint8_t bit = 0; bit < 8; ++bit) {
            damaged.back() = static_cast<uint8_t>(ESP_PACKET_END ^ (1u << bit));
            for (bool together : {false, true}) {
                setUp();
                TEST_ASSERT_TRUE(queue.tryOnNotify(damaged.data(), damaged.size(), kCharacteristic,
                                                   kSession, 100, 1));
                if (!together) queue.process();
                deliver(good, 2, 110);
                AlertData priority;
                TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
                TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
                TEST_ASSERT_TRUE(parser.hasFreshAlertTable(110, 0));
                tearDown();
            }
        }
    }
}

void test_extra_byte_before_trailer_cannot_delay_next_alert() {
    auto damaged = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
    damaged[8] = 0xD6;
    damaged[9] = 0xEA;
    damaged[12] = static_cast<uint8_t>(damaged[12] - 0x90 + 0xD6 + 0xEA);
    damaged.insert(damaged.end() - 1, 0);
    deliver(damaged, 1, 100);
    TEST_ASSERT_FALSE(queue.consumeParsedFlag());
    deliver(makeAlertFrame(1, 1, 34700, 0x22, 0x80), 2, 110);
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    TEST_ASSERT_TRUE(parser.hasFreshAlertTable(110, 0));
}

void test_truncated_v1_prefix_before_a_new_warning_preserves_split_headers() {
    for (size_t keep : {3, 10, 11, 12, 13}) {
        auto prior = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
        prior[8] = 0xD6;
        prior[9] = 0xEA;
        prior[12] = static_cast<uint8_t>(prior[12] - 0x90 + 0xD6 + 0xEA);
        prior.resize(keep);
        const auto valid = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
        for (size_t split = 1; split <= valid.size(); ++split) {
            setUp();
            deliver(prior, 1, 100);
            TEST_ASSERT_FALSE(queue.consumeParsedFlag());
            deliver(std::vector<uint8_t>(valid.begin(), valid.begin() + split), 2, 110);
            if (split != valid.size()) {
                TEST_ASSERT_FALSE(queue.consumeParsedFlag());
                deliver(std::vector<uint8_t>(valid.begin() + split, valid.end()), 3, 111);
            }
            AlertData priority;
            TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
            TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
            tearDown();
        }
    }
}

void test_truncated_alert_cannot_borrow_a_frequency_as_its_end_marker() {
    for (bool checksum : {false, true}) {
        setUp();
        auto partial = makeAlertFrame(1, 1, 24150, 0x24, 0x80);
        if (!checksum) {
            partial[2] = 0xE9;
            partial[4] = 7;
        }
        partial.resize(checksum ? 6 : 5);
        deliver(partial, 1, 100);
        const auto next = makeAlertFrame(1, 1, 24235, 0x24, 0x80);
        TEST_ASSERT_EQUAL_HEX8(ESP_PACKET_END, next[7]);
        deliver(std::vector<uint8_t>(next.begin(), next.begin() + 8), 2, 110);
        TEST_ASSERT_FALSE(queue.consumeParsedFlag());
        deliver(std::vector<uint8_t>(next.begin() + 8, next.end()), 3, 111);
        AlertData priority;
        TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
        TEST_ASSERT_EQUAL_UINT16(24235, priority.frequency);
        tearDown();
    }
}

void test_truncated_alert_does_not_swallow_a_complete_seven_byte_reply() {
    auto damaged = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
    damaged[4] ^= 1;
    damaged.resize(7);
    deliver(damaged, 1, 100);
    // The reply's end coincides with the missing alert's usual trailer.
    deliver({ESP_PACKET_START, 0xD6, 0xE9, PACKET_ID_RESP_MAX_SWEEP_INDEX, 1, 3, ESP_PACKET_END}, 2, 110);
    TEST_ASSERT_TRUE(queue.consumeParsedFlag());
    TEST_ASSERT_TRUE(parser.sweepMaxObservation().available);
    TEST_ASSERT_EQUAL_UINT8(3, parser.sweepMaxObservation().maxIndex);
}

void test_damaged_length_followed_by_destination_like_row_does_not_block_recovery() {
    // AA DD resembles a start and destination, but the frequency is not an originator.
    auto damaged = makeAlertFrame(13, 13, 24150, 0x24, 0);
    damaged[4] = ESP_PACKET_START;
    deliver(damaged, 1, 100);
    TEST_ASSERT_FALSE(queue.consumeParsedFlag());

    deliver(makeAlertFrame(1, 1, 34700, 0x22, 0x80), 2, 110);
    AlertData priority;
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
    TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
}

void test_alert_destination_compatibility_keeps_origin_checksum_and_shape_validation() {
    // Valid baseline, then rejected rows must neither replace nor clear it.
    const auto baseline = makeAlertFrame(1, 1, 34700, 0x22, 0x80);
    deliver(baseline, 1, 100);
    queue.consumeParsedFlag();
    const std::vector<std::vector<uint8_t>> rejected{
        // Foreign destination D5, with a valid checksum.
        {0xAA, 0xD5, 0xEA, 0x43, 0x08, 0, 0, 0, 0, 0, 0, 0, 0xB4, 0xAB},
        // Accessory origin E6, with a valid checksum.
        {0xAA, 0xD6, 0xE6, 0x43, 0x08, 0, 0, 0, 0, 0, 0, 0, 0xB1, 0xAB},
        // Corrupt checksum for D6 and D8.
        {0xAA, 0xD6, 0xEA, 0x43, 0x08, 0, 0, 0, 0, 0, 0, 0, 0xB4, 0xAB},
        {0xAA, 0xD8, 0xEA, 0x43, 0x08, 0, 0, 0, 0, 0, 0, 0, 0xB6, 0xAB},
        // Six data bytes instead of seven, with valid checksum and framing.
        {0xAA, 0xD6, 0xEA, 0x43, 0x07, 0, 0, 0, 0, 0, 0, 0xB4, 0xAB},
    };
    uint32_t ingress = 1;
    for (const auto& frame : rejected) {
        ++ingress;
        deliver(frame, ingress, 100 + ingress);
        TEST_ASSERT_FALSE(queue.consumeParsedFlag());
        TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
        AlertData priority;
        TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
        TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
    }
}

void test_fresh_max_after_retry_cannot_complete_capture_from_old_definitions() {
    // These are the exact canonical responses used by the generated emulator.
    // Its first max request is rejected, while the first definitions request
    // produces rows before the retried max response. The queue retains those
    // rows until the first response to the new definitions request is parsed.
    const std::vector<uint8_t> sections{
        0xAA, 0xD6, 0xEA, 0x23, 0x0B, 0x12, 0x61, 0xA8, 0x5D, 0xC0,
        0x22, 0x8C, 0xA0, 0x80, 0xE8, 0x86, 0xAB};
    const std::vector<uint8_t> maxIndex{0xAA, 0xD6, 0xEA, 0x20, 0x02, 0x01, 0x8D, 0xAB};
    const std::vector<uint8_t> kDefinition{
        0xAA, 0xD6, 0xEA, 0x17, 0x06, 0x80, 0x5E, 0x56, 0x5D, 0xF2, 0x0A, 0xAB};
    const std::vector<uint8_t> kaDefinition{
        0xAA, 0xD6, 0xEA, 0x17, 0x06, 0x81, 0x85, 0x98, 0x85, 0x34, 0xDE, 0xAB};
    client.beginSessionSweepSectionsCapture(1);
    client.beginSessionSweepMaxCapture(1);
    client.beginSessionSweepDefinitionsCapture(1);
    deliver(sections, 2, 100);
    deliver(kDefinition, 3, 101);
    deliver(kaDefinition, 4, 102);
    TEST_ASSERT_TRUE(client.hasSessionSweepSectionsCapture());
    TEST_ASSERT_FALSE(client.hasSessionSweepMaxCapture());
    TEST_ASSERT_FALSE(client.hasSessionSweepDefinitionsCapture());
    TEST_ASSERT_EQUAL_UINT64(3, parser.sweepDefinitionsObservation().presentMask);

    // As in connected followup, both retry requests have been sent before
    // the queued max response is processed. A complete *old* table cannot
    // authorize the stable callback for this new definitions boundary.
    client.beginSessionSweepMaxCapture(4);
    client.beginSessionSweepDefinitionsCapture(4);
    deliver(maxIndex, 5, 103);
    TEST_ASSERT_TRUE(client.hasSessionSweepMaxCapture());
    TEST_ASSERT_FALSE(client.hasSessionSweepDefinitionsCapture());
    TEST_ASSERT_EQUAL_UINT32(3, parser.sweepDefinitionsObservation().ingressSequences[0]);
    TEST_ASSERT_EQUAL_UINT32(4, parser.sweepDefinitionsObservation().ingressSequences[1]);

    deliver(kDefinition, 6, 104);
    TEST_ASSERT_FALSE(client.hasSessionSweepDefinitionsCapture());
    TEST_ASSERT_EQUAL_UINT64(1, parser.sweepDefinitionsObservation().presentMask);
    deliver(kaDefinition, 7, 105);
    TEST_ASSERT_TRUE(client.hasSessionSweepDefinitionsCapture());
    TEST_ASSERT_EQUAL_UINT32(6, parser.sweepDefinitionsObservation().ingressSequences[0]);
    TEST_ASSERT_EQUAL_UINT32(7, parser.sweepDefinitionsObservation().ingressSequences[1]);
}

std::vector<uint8_t> makeSweepResponse(uint8_t packetId, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> frame{0xAA, 0xD6, 0xEA, packetId, static_cast<uint8_t>(payload.size() + 1)};
    frame.insert(frame.end(), payload.begin(), payload.end());
    uint8_t checksum = 0;
    for (uint8_t byte : frame) checksum = static_cast<uint8_t>(checksum + byte);
    frame.push_back(checksum);
    frame.push_back(0xAB);
    return frame;
}

std::vector<uint8_t> makeSweepSections(const std::vector<uint8_t>& indices) {
    const uint16_t lower[] = {24000, 33400, 34510, 35010};
    const uint16_t upper[] = {25000, 34500, 35000, 36000};
    std::vector<uint8_t> payload;
    for (uint8_t index : indices) {
        payload.insert(payload.end(), {static_cast<uint8_t>((index << 4) | 4),
            static_cast<uint8_t>(upper[index - 1] >> 8), static_cast<uint8_t>(upper[index - 1]),
            static_cast<uint8_t>(lower[index - 1] >> 8), static_cast<uint8_t>(lower[index - 1])});
    }
    return makeSweepResponse(PACKET_ID_RESP_SWEEP_SECTIONS, payload);
}

std::vector<uint8_t> makeOverflowSweepSections(bool newer, bool checksum) {
    const uint16_t lower[] = {static_cast<uint16_t>(newer ? (checksum ? 24001 : 24002) : 24000),
                              static_cast<uint16_t>(newer ? 33399 : 33400),
                              static_cast<uint16_t>(newer ? 35001 : 35000)};
    const uint16_t upper[] = {25000, 34500, 36000};
    std::vector<uint8_t> payload;
    for (uint8_t index = 0; index < 3; ++index) {
        payload.insert(payload.end(), {static_cast<uint8_t>(((index + 1u) << 4) | 3),
            static_cast<uint8_t>(upper[index] >> 8), static_cast<uint8_t>(upper[index]),
            static_cast<uint8_t>(lower[index] >> 8), static_cast<uint8_t>(lower[index])});
    }
    auto frame = makeSweepResponse(PACKET_ID_RESP_SWEEP_SECTIONS, payload);
    if (!checksum) {
        frame[2] = 0xE9;
        --frame[4];
        frame.erase(frame.end() - 2);
    }
    return frame;
}

std::vector<uint8_t> sweepSectionChunk(const std::vector<uint8_t>& frame, bool tail) {
    std::vector<uint8_t> chunk{static_cast<uint8_t>(tail ? 0x22 : 0x12)};
    chunk.insert(chunk.end(), tail ? frame.begin() + 19 : frame.begin(),
                 tail ? frame.end() : frame.begin() + 19);
    return chunk;
}

void assertOverflowSweepSections(bool newer, bool checksum) {
    const auto& sections = parser.sweepSectionsObservation();
    TEST_ASSERT_TRUE(client.hasSessionSweepSectionsCapture());
    TEST_ASSERT_TRUE(sections.complete);
    TEST_ASSERT_FALSE(sections.poisoned);
    TEST_ASSERT_EQUAL_UINT16(7, sections.presentMask);
    TEST_ASSERT_EQUAL_UINT16(newer ? (checksum ? 24001 : 24002) : 24000, sections.sections[0].lowerMHz);
    TEST_ASSERT_EQUAL_UINT16(newer ? 33399 : 33400, sections.sections[1].lowerMHz);
    TEST_ASSERT_EQUAL_UINT16(newer ? 35001 : 35000, sections.sections[2].lowerMHz);
}

void checkOverflowSweepCapture(bool checksum, bool shortReportsGap, uint32_t ingress) {
    setUp();
    const auto oldFrame = makeOverflowSweepSections(false, checksum);
    const auto newFrame = makeOverflowSweepSections(true, checksum);
    const auto filler = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
    const auto enqueue = [&](const std::vector<uint8_t>& bytes, uint16_t characteristic) {
        if (++ingress == 0) ++ingress;
        return queue.tryOnNotify(bytes.data(), bytes.size(), characteristic, kSession, 100, ingress);
    };
    TEST_ASSERT_TRUE(enqueue(filler, kCharacteristic));
    queue.process();
    client.beginSessionSweepSectionsCapture(ingress);
    TEST_ASSERT_TRUE(enqueue(sweepSectionChunk(oldFrame, false), 0xB4E0));
    queue.process();

    // Saturate the production default queue, losing the old tail and the next
    // head. For EAh the differing prefixes have equal additive sums; E9h needs
    // no checksum collision. Either hybrid would otherwise be canonical.
    for (size_t index = 0; index < BleQueueModule::Config{}.queueDepth; ++index) {
        TEST_ASSERT_TRUE(enqueue(filler, kCharacteristic));
    }
    TEST_ASSERT_FALSE(enqueue(sweepSectionChunk(oldFrame, true), 0xB4E0));
    TEST_ASSERT_FALSE(enqueue(sweepSectionChunk(newFrame, false), 0xB4E0));
    queue.process();
    queue.process();
    if (shortReportsGap) {
        TEST_ASSERT_TRUE(enqueue(filler, kCharacteristic));
        queue.process();
    }
    TEST_ASSERT_TRUE(enqueue(sweepSectionChunk(newFrame, true), 0xB4E0));
    queue.process();
    TEST_ASSERT_EQUAL_UINT32(2, HealthCounters::inputDrops());
    TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
    TEST_ASSERT_FALSE(parser.sweepSectionsObservation().available);
    TEST_ASSERT_TRUE(client.sweepSectionsResetPending);

    // Recovery must not keep the orphan tail and splice it onto the next
    // reply's head. Both halves of that next reply must arrive before capture.
    TEST_ASSERT_TRUE(enqueue(sweepSectionChunk(oldFrame, false), 0xB4E0));
    queue.process();
    TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
    TEST_ASSERT_FALSE(parser.sweepSectionsObservation().available);
    const uint32_t firstFreshIngress = ingress;
    TEST_ASSERT_TRUE(enqueue(sweepSectionChunk(oldFrame, true), 0xB4E0));
    queue.process();
    assertOverflowSweepSections(false, checksum);
    TEST_ASSERT_EQUAL_UINT32(firstFreshIngress, parser.sweepSectionsObservation().ingressSequence);
    TEST_ASSERT_EQUAL_UINT32(2, HealthCounters::inputDrops());
    tearDown();
}

void test_sweep_between_damaged_alert_fragments_preserves_next_warning() {
    auto damaged = makeAlertFrame(1, 1, 24234, 0x24, 0x80);
    damaged[8] = 0xD6;
    damaged[9] = 0xEA;
    damaged[12] = static_cast<uint8_t>(damaged[12] - 0x90 + 0xD6 + 0xEA);
    damaged[4] ^= 1;
    const auto sections = makeOverflowSweepSections(true, true);
    const auto head = sweepSectionChunk(sections, false);
    const auto tail = sweepSectionChunk(sections, true);
    for (size_t split = 1; split < damaged.size(); ++split) {
        for (bool drain : {false, true}) {
            setUp();
            client.beginSessionSweepSectionsCapture(1);
            deliver({damaged.begin(), damaged.begin() + split}, 1, 100);
            TEST_ASSERT_TRUE(queue.tryOnNotify(head.data(), head.size(), 0xB4E0, kSession, 101, 2));
            TEST_ASSERT_TRUE(queue.tryOnNotify(tail.data(), tail.size(), 0xB4E0, kSession, 102, 3));
            if (drain) queue.process();
            deliver({damaged.begin() + split, damaged.end()}, 4, 103);
            deliver(makeAlertFrame(1, 1, 34700, 0x22, 0x80), 5, 110);
            AlertData priority;
            TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
            TEST_ASSERT_EQUAL_UINT16(34700, priority.frequency);
            assertOverflowSweepSections(true, true);
            tearDown();
        }
    }
}

void test_overflow_cannot_mix_checksummed_sweep_fragments() {
    checkOverflowSweepCapture(true, false, 0);
    checkOverflowSweepCapture(true, false, UINT32_MAX - 27u);
}

void test_overflow_cannot_mix_checksum_free_sweep_fragments() {
    checkOverflowSweepCapture(false, false, 0);
    checkOverflowSweepCapture(false, false, UINT32_MAX - 27u);
}

void test_short_notification_gap_also_discards_incomplete_long_sweep() {
    checkOverflowSweepCapture(true, true, 0);
    checkOverflowSweepCapture(false, true, UINT32_MAX - 27u);
}

void test_intact_sweep_fragments_survive_short_interleaving_and_index_order() {
    for (const bool checksum : {true, false}) {
        for (const bool newer : {true, false}) {
            for (const bool tailFirst : {true, false}) {
                setUp();
                const auto frame = makeOverflowSweepSections(newer, checksum);
                client.beginSessionSweepSectionsCapture(1);
                const auto first = sweepSectionChunk(frame, tailFirst);
                const auto second = sweepSectionChunk(frame, !tailFirst);
                TEST_ASSERT_TRUE(queue.tryOnNotify(first.data(), first.size(), 0xB4E0, kSession, 100, 2));
                queue.process();
                deliver(makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3}), 3, 101);
                TEST_ASSERT_TRUE(queue.tryOnNotify(second.data(), second.size(), 0xB4E0, kSession, 102, 4));
                queue.process();
                assertOverflowSweepSections(newer, checksum);
                TEST_ASSERT_EQUAL_UINT32(2, parser.sweepSectionsObservation().ingressSequence);
                TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
                tearDown();
            }
        }
    }
}

void test_gap_after_completed_held_long_sweep_preserves_capture() {
    const auto shortFrame = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
    const auto longFrame = makeOverflowSweepSections(false, true);
    client.beginSessionSweepSectionsCapture(1);
    TEST_ASSERT_TRUE(queue.tryOnNotify(shortFrame.data(), 4, kCharacteristic, kSession, 100, 2));
    uint32_t ingress = 2;
    for (const bool tail : {false, true}) {
        const auto chunk = sweepSectionChunk(longFrame, tail);
        TEST_ASSERT_TRUE(queue.tryOnNotify(chunk.data(), chunk.size(), 0xB4E0, kSession, 101, ++ingress));
    }
    queue.process();
    TEST_ASSERT_TRUE(queue.longRxComplete());
    TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
    // The loss is after the complete long frame, while its older short peer
    // still needs a tail. That gap must not erase already complete evidence.
    TEST_ASSERT_TRUE(queue.tryOnNotify(shortFrame.data() + 4, shortFrame.size() - 4,
                                      kCharacteristic, kSession, 102, ingress + 2));
    queue.process();
    assertOverflowSweepSections(false, true);
    TEST_ASSERT_EQUAL_UINT32(3, parser.sweepSectionsObservation().ingressSequence);
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());

    // Publishing the held frame must not forget that subsequent orphan tails
    // still need a new head before they can contribute to another capture.
    ingress += 2;
    client.beginSessionSweepSectionsCapture(ingress);
    const auto nextFrame = makeOverflowSweepSections(true, true);
    for (const auto& chunk : {sweepSectionChunk(nextFrame, true), sweepSectionChunk(longFrame, false)}) {
        TEST_ASSERT_TRUE(queue.tryOnNotify(chunk.data(), chunk.size(), 0xB4E0, kSession, 103, ++ingress));
        queue.process();
        TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
        TEST_ASSERT_TRUE(client.sweepSectionsResetPending);
    }
    const uint32_t firstFreshIngress = ingress;
    const auto tail = sweepSectionChunk(longFrame, true);
    TEST_ASSERT_TRUE(queue.tryOnNotify(tail.data(), tail.size(), 0xB4E0, kSession, 104, ++ingress));
    queue.process();
    assertOverflowSweepSections(false, true);
    TEST_ASSERT_EQUAL_UINT32(firstFreshIngress, parser.sweepSectionsObservation().ingressSequence);
}

void test_new_session_restores_tail_first_long_capture_after_gap() {
    const auto filler = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
    deliver(filler, 1, 100);
    deliver(filler, 3, 101); // Require a new long head in the outgoing session.
    queue.closeSession();
    queue.openSession(kSession + 1u);
    client.beginSessionSweepSectionsCapture(3);
    const auto frame = makeOverflowSweepSections(false, true);
    uint32_t ingress = 3;
    for (const bool tail : {true, false}) {
        const auto chunk = sweepSectionChunk(frame, tail);
        TEST_ASSERT_TRUE(queue.tryOnNotify(chunk.data(), chunk.size(), 0xB4E0,
                                          kSession + 1u, 102, ++ingress));
        queue.process();
    }
    assertOverflowSweepSections(false, true);
    TEST_ASSERT_EQUAL_UINT32(4, parser.sweepSectionsObservation().ingressSequence);
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
}

void checkSweepSectionsCapture(bool includeOld, bool completeOldBeforeRequest, uint32_t ingress = 0) {
    setUp();
    // Both replies contain the same valid geometry and grouping: sections 1..3
    // in a 22-byte B4E0 frame, section 4 in a 12-byte B2CE frame.
    const auto longFrame = makeSweepSections({1, 2, 3});
    const auto shortFrame = makeSweepSections({4});
    TEST_ASSERT_EQUAL_UINT32(22, longFrame.size());
    TEST_ASSERT_EQUAL_UINT32(12, shortFrame.size());
    std::vector<uint8_t> head{0x12};
    head.insert(head.end(), longFrame.begin(), longFrame.begin() + 19);
    std::vector<uint8_t> tail{0x22};
    tail.insert(tail.end(), longFrame.begin() + 19, longFrame.end());
    uint32_t nowMs = 100;
    const auto send = [&](const std::vector<uint8_t>& bytes, uint16_t characteristic) {
        if (++ingress == 0) ++ingress;
        TEST_ASSERT_TRUE(queue.tryOnNotify(bytes.data(), bytes.size(), characteristic,
                                          kSession, nowMs++, ingress));
        queue.process();
    };
    send(makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3}), kCharacteristic);
    if (includeOld) {
        send(head, 0xB4E0);
        if (completeOldBeforeRequest) send(tail, 0xB4E0);
        send(shortFrame, kCharacteristic);
    }
    client.beginSessionSweepSectionsCapture(ingress);
    send(shortFrame, kCharacteristic);
    TEST_ASSERT_FALSE(parser.sweepSectionsObservation().poisoned);
    TEST_ASSERT_EQUAL_UINT16(8, parser.sweepSectionsObservation().presentMask);
    const uint32_t freshIngress = ingress;
    if (includeOld && !completeOldBeforeRequest) {
        // Only cross-characteristic delivery is delayed; each characteristic
        // retains its own order. The stale tail must leave the fresh row intact.
        send(tail, 0xB4E0);
        TEST_ASSERT_EQUAL_UINT16(8, parser.sweepSectionsObservation().presentMask);
        TEST_ASSERT_EQUAL_UINT32(freshIngress, parser.sweepSectionsObservation().ingressSequence);
        TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
    }
    send(head, 0xB4E0);
    send(tail, 0xB4E0);
    TEST_ASSERT_FALSE(parser.sweepSectionsObservation().poisoned);
    TEST_ASSERT_TRUE(parser.sweepSectionsObservation().complete);
    TEST_ASSERT_TRUE(client.hasSessionSweepSectionsCapture());
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());

    // A genuinely fresh duplicate remains invalid and revokes capture.
    send(shortFrame, kCharacteristic);
    TEST_ASSERT_TRUE(parser.sweepSectionsObservation().poisoned);
    TEST_ASSERT_FALSE(client.hasSessionSweepSectionsCapture());
    tearDown();
}

void test_stale_long_sweep_sections_cannot_poison_new_capture() {
    checkSweepSectionsCapture(true, false);
    checkSweepSectionsCapture(true, false, UINT32_MAX - 3u);
}

void test_completed_old_sweep_reply_before_request_control() {
    checkSweepSectionsCapture(true, true);
}

void test_sweep_capture_without_old_reply_control() {
    checkSweepSectionsCapture(false, false);
}

void test_pre_request_sweep_replies_leave_collectors_and_resets_untouched() {
    const auto sections = makeSweepSections({4});
    const auto maximum = makeSweepResponse(PACKET_ID_RESP_MAX_SWEEP_INDEX, {0});
    const auto definition = makeSweepResponse(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0x56, 0x5D, 0xF2});
    uint32_t ingress = 0;
    for (const auto& frame : {sections, maximum, definition}) {
        ++ingress;
        TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data(), frame.size(), kCharacteristic,
                                          kSession, 100 + ingress, ingress));
    }
    client.beginSessionSweepSectionsCapture(ingress);
    client.beginSessionSweepMaxCapture(ingress);
    client.beginSessionSweepDefinitionsCapture(ingress);
    queue.process();
    TEST_ASSERT_FALSE(parser.sweepSectionsObservation().available);
    TEST_ASSERT_FALSE(parser.sweepMaxObservation().available);
    TEST_ASSERT_EQUAL_UINT64(0, parser.sweepDefinitionsObservation().presentMask);
    TEST_ASSERT_TRUE(client.sweepSectionsResetPending);
    TEST_ASSERT_TRUE(client.sweepMaxResetPending);
    TEST_ASSERT_TRUE(client.sweepDefinitionsResetPending);
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());

    deliver(sections, 4, 104);
    deliver(maximum, 5, 105);
    deliver(definition, 6, 106);
    TEST_ASSERT_EQUAL_UINT16(8, parser.sweepSectionsObservation().presentMask);
    TEST_ASSERT_TRUE(client.hasSessionSweepMaxCapture());
    TEST_ASSERT_TRUE(client.hasSessionSweepDefinitionsCapture());
}

void test_sweep_replies_without_request_boundaries_still_parse() {
    // Starting a sections request must not suppress the other response kinds
    // before their own requests. No request at all also preserves passive data.
    for (const bool sectionsRequested : {false, true}) {
        setUp();
        if (sectionsRequested) client.beginSessionSweepSectionsCapture(1);
        deliver(makeSweepSections({4}), 2, 102);
        deliver(makeSweepResponse(PACKET_ID_RESP_MAX_SWEEP_INDEX, {0}), 3, 103);
        deliver(makeSweepResponse(PACKET_ID_RESP_SWEEP_DEFINITION,
                                  {0x80, 0x5E, 0x56, 0x5D, 0xF2}), 4, 104);
        TEST_ASSERT_EQUAL_UINT16(8, parser.sweepSectionsObservation().presentMask);
        TEST_ASSERT_TRUE(parser.sweepMaxObservation().available);
        TEST_ASSERT_EQUAL_UINT64(1, parser.sweepDefinitionsObservation().presentMask);
        TEST_ASSERT_FALSE(client.hasSessionSweepMaxCapture());
        TEST_ASSERT_FALSE(client.hasSessionSweepDefinitionsCapture());
        TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
        tearDown();
    }
}

void test_gap_seen_by_indexed_packet_cannot_splice_short_alert_fragments() {
    for (bool checksummed : {false, true}) {
        setUp();
        auto prior = makeAlertFrame(1, 1, 34500, 0x22, 0x80);
        auto next = makeAlertFrame(1, 1, 34755, 0x82, 0x80);
        if (!checksummed) {
            for (auto* row : {&prior, &next}) {
                (*row)[2] = 0xE9;
                --(*row)[4];
                row->erase(row->end() - 2);
            }
        }
        // Lose the old tail and new head. Their sums collide even for EA.
        deliver(std::vector<uint8_t>(prior.begin(), prior.begin() + 8), 1, 100);
        auto volume = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
        volume.insert(volume.begin(), 0x11);
        TEST_ASSERT_TRUE(queue.tryOnNotify(volume.data(), volume.size(), 0xB4E0, kSession, 103, 4));
        deliver(std::vector<uint8_t>(next.begin() + 8, next.end()), 5, 104);
        queue.process();
        TEST_ASSERT_TRUE(parser.getDisplayState().hasVolumeData);
        TEST_ASSERT_EQUAL_UINT8(5, parser.getDisplayState().mainVolume);
        TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
        deliver(next, 6, 105);
        AlertData alert;
        TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(alert));
        TEST_ASSERT_EQUAL_UINT16(34755, alert.frequency);
        TEST_ASSERT_EQUAL(DIR_REAR, alert.direction);
        tearDown();
    }
}

void test_indexed_head_after_loss_invalidates_older_table_before_short_rows() {
    const auto before = makeAlertFrame(1, 2, 24150, 0x24, 0x80);
    const auto priorTail = makeAlertFrame(2, 2, 34700, 0x22, 0);
    const auto fresh = makeAlertFrame(1, 2, 24200, 0x24, 0x80);
    const auto response = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
    std::vector<uint8_t> head{0x12}, tail{0x22};
    head.insert(head.end(), response.begin(), response.begin() + 5);
    tail.insert(tail.end(), response.begin() + 5, response.end());
    deliver(before, 1, 100);
    TEST_ASSERT_TRUE(queue.tryOnNotify(head.data(), head.size(), 0xB4E0, kSession, 101, 3));
    deliver(priorTail, 4, 102);
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
    deliver(fresh, 5, 103);
    TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
    // Completing the indexed reply must not invalidate the fresh row again.
    TEST_ASSERT_TRUE(queue.tryOnNotify(tail.data(), tail.size(), 0xB4E0, kSession, 104, 6));
    deliver(priorTail, 7, 105);
    TEST_ASSERT_EQUAL_UINT32(2, parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT16(24200, parser.getAllAlerts()[0].frequency);
    TEST_ASSERT_EQUAL_UINT8(5, parser.getDisplayState().mainVolume);
}

void test_short_frame_gap_rejects_hybrid_and_recovers_after_overflow() {
    for (bool checksummed : {false, true}) {
        for (uint32_t firstSequence : {uint32_t{1}, UINT32_MAX - 24u}) {
            setUp();
            auto first = makeAlertFrame(1, 1, 34500, 0x22, 0x80);
            auto next = makeAlertFrame(1, 1, 34755, 0x82, 0x80);
            if (!checksummed) {
                first[2] = next[2] = 0xE9;
                --first[4];
                --next[4];
                first.erase(first.end() - 2);
                next.erase(next.end() - 2);
            }
            const auto filler = makeSweepResponse(PACKET_ID_RESP_CURRENT_VOLUME, {5, 3});
            uint32_t sequence = firstSequence;
            uint32_t now = UINT32_MAX - 24u;
            const auto enqueue = [&](const uint8_t* data, size_t size) {
                const uint32_t ingress = sequence++;
                if (sequence == 0) ++sequence;
                return queue.tryOnNotify(data, size, kCharacteristic, kSession, now++, ingress);
            };
            // Production capacity: 23 complete replies and the first prefix.
            for (size_t i = 0; i < 23; ++i) TEST_ASSERT_TRUE(enqueue(filler.data(), filler.size()));
            TEST_ASSERT_TRUE(enqueue(first.data(), 8));
            TEST_ASSERT_FALSE(enqueue(first.data() + 8, first.size() - 8));
            TEST_ASSERT_FALSE(enqueue(next.data(), 8));
            queue.process();
            queue.process();
            TEST_ASSERT_TRUE(enqueue(next.data() + 8, next.size() - 8));
            queue.process();
            TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
            TEST_ASSERT_FALSE(parser.hasFreshAlertTable(now));
            TEST_ASSERT_EQUAL_UINT32(2, HealthCounters::inputDrops());
            TEST_ASSERT_TRUE(enqueue(next.data(), next.size()));
            queue.process();
            AlertData alert;
            TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(alert));
            TEST_ASSERT_EQUAL_UINT32(34755, alert.frequency);
            TEST_ASSERT_EQUAL(DIR_REAR, alert.direction);
            TEST_ASSERT_TRUE(parser.hasFreshAlertTable(now));
            tearDown();
        }
    }
}

void test_short_gap_preserves_complete_frames_and_resyncs_split_headers() {
    for (size_t split : {size_t{1}, size_t{4}, size_t{8}}) {
        setUp();
        const auto before = makeAlertFrame(1, 1, 24150, 0x24, 0x80);
        const auto partial = makeAlertFrame(1, 1, 34500, 0x22, 0x80);
        const auto after = makeAlertFrame(1, 1, 34755, 0x82, 0x80);
        std::vector<uint8_t> notification = before;
        notification.insert(notification.end(), partial.begin(), partial.begin() + split);
        std::vector<uint16_t> published;
        parser.setAlertTableObserver([](const AlertData* rows, size_t count, uint8_t,
                                        uint32_t, void* context) {
            if (count) static_cast<std::vector<uint16_t>*>(context)->push_back(rows[0].frequency);
        }, &published);
        TEST_ASSERT_TRUE(queue.tryOnNotify(notification.data(), notification.size(), kCharacteristic,
                                          kSession, 100, 1));
        // Lost notification 2. A valid frame begins exactly at the boundary.
        TEST_ASSERT_TRUE(queue.tryOnNotify(after.data(), after.size(), kCharacteristic, kSession, 101, 3));
        queue.process();
        TEST_ASSERT_EQUAL_UINT32(2, published.size());
        TEST_ASSERT_EQUAL_UINT16(24150, published[0]);
        TEST_ASSERT_EQUAL_UINT16(34755, published[1]);
        TEST_ASSERT_TRUE(parser.hasFreshAlertTable(101));
        tearDown();
    }
}

void test_short_frame_split_without_gap_remains_valid_for_both_origins() {
    for (bool checksummed : {false, true}) {
        for (size_t split : {size_t{1}, size_t{4}, size_t{8}}) {
            setUp();
            auto frame = makeAlertFrame(1, 1, 34500, 0x22, 0x80);
            if (!checksummed) {
                frame[2] = 0xE9;
                --frame[4];
                frame.erase(frame.end() - 2);
            }
            TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data(), split, kCharacteristic, kSession, 100, UINT32_MAX));
            queue.process();
            TEST_ASSERT_EQUAL_UINT32(0, parser.getAlertCount());
            TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data() + split, frame.size() - split,
                                              kCharacteristic, kSession, 101, 1));
            queue.process();
            TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
            TEST_ASSERT_EQUAL_UINT32(34500, parser.getAllAlerts()[0].frequency);
            TEST_ASSERT_TRUE(parser.hasFreshAlertTable(100, 0));
            TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
            tearDown();
        }
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_bad_alert_length_cannot_delay_the_next_valid_row);
    RUN_TEST(test_bad_alert_length_with_embedded_start_cannot_delay_ka);
    RUN_TEST(test_damaged_row_with_address_like_strengths_preserves_next_alert);
    RUN_TEST(test_bad_alert_trailer_with_address_like_strengths_cannot_delay_ka);
    RUN_TEST(test_extra_byte_before_trailer_cannot_delay_next_alert);
    RUN_TEST(test_truncated_v1_prefix_before_a_new_warning_preserves_split_headers);
    RUN_TEST(test_truncated_alert_cannot_borrow_a_frequency_as_its_end_marker);
    RUN_TEST(test_truncated_alert_does_not_swallow_a_complete_seven_byte_reply);
    RUN_TEST(test_damaged_length_followed_by_destination_like_row_does_not_block_recovery);
    RUN_TEST(test_gap_seen_by_indexed_packet_cannot_splice_short_alert_fragments);
    RUN_TEST(test_indexed_head_after_loss_invalidates_older_table_before_short_rows);
    RUN_TEST(test_short_frame_gap_rejects_hybrid_and_recovers_after_overflow);
    RUN_TEST(test_short_gap_preserves_complete_frames_and_resyncs_split_headers);
    RUN_TEST(test_short_frame_split_without_gap_remains_valid_for_both_origins);
    RUN_TEST(test_split_alert_cannot_reopen_a_newer_clear_or_erase_a_newer_alert);
    RUN_TEST(test_delayed_clear_retires_only_rows_before_its_first_fragment);
    RUN_TEST(test_completed_long_clear_cannot_overtake_newer_short_alert);
    RUN_TEST(test_completed_long_row_cannot_overtake_newer_short_alert);
    RUN_TEST(test_publication_order_controls_all_short_and_drain_between);
    RUN_TEST(test_held_long_waits_only_for_the_older_short_frame);
    RUN_TEST(test_complete_table_retires_orphan_rows_from_other_counts);
    RUN_TEST(test_complete_count_transition_without_orphan_publishes_only_complete_tables);
    RUN_TEST(test_queue_gap_prevents_cross_cycle_alert_table_publication);
    RUN_TEST(test_batched_alert_rows_keep_their_arrival_age);
    RUN_TEST(test_delayed_partial_alert_frame_keeps_its_first_arrival_age);
    RUN_TEST(test_held_long_row_completes_older_table_before_short_refresh);
    RUN_TEST(test_held_long_row_does_not_overwrite_a_newer_short_copy);
    RUN_TEST(test_two_long_frames_behind_partial_short_recover_without_losing_complete_alerts);
    RUN_TEST(test_spec_busy_broadcast_reaches_request_owner_but_targeted_busy_does_not);
    RUN_TEST(test_older_gen2_targeted_alerts_and_current_broadcasts_reach_the_alert_table);
    RUN_TEST(test_targeted_alerts_do_not_wait_for_firmware_version_discovery);
    RUN_TEST(test_long_characteristic_alert_envelopes_reach_real_parser_and_clear);
    RUN_TEST(test_alert_destination_compatibility_keeps_origin_checksum_and_shape_validation);
    RUN_TEST(test_fresh_max_after_retry_cannot_complete_capture_from_old_definitions);
    RUN_TEST(test_sweep_between_damaged_alert_fragments_preserves_next_warning);
    RUN_TEST(test_overflow_cannot_mix_checksummed_sweep_fragments);
    RUN_TEST(test_overflow_cannot_mix_checksum_free_sweep_fragments);
    RUN_TEST(test_short_notification_gap_also_discards_incomplete_long_sweep);
    RUN_TEST(test_intact_sweep_fragments_survive_short_interleaving_and_index_order);
    RUN_TEST(test_gap_after_completed_held_long_sweep_preserves_capture);
    RUN_TEST(test_new_session_restores_tail_first_long_capture_after_gap);
    RUN_TEST(test_stale_long_sweep_sections_cannot_poison_new_capture);
    RUN_TEST(test_completed_old_sweep_reply_before_request_control);
    RUN_TEST(test_sweep_capture_without_old_reply_control);
    RUN_TEST(test_pre_request_sweep_replies_leave_collectors_and_resets_untouched);
    RUN_TEST(test_sweep_replies_without_request_boundaries_still_parse);
    return UNITY_END();
}
