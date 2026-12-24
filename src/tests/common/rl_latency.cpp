// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/rl_latency.h"

using namespace std::chrono_literals;
using Catch::Approx;
using RL::Latency::Clock;
using RL::Latency::Meter;

namespace {
std::int64_t Ns(Clock::time_point time) {
    return std::chrono::nanoseconds(time.time_since_epoch()).count();
}
const Clock::time_point Start = Clock::time_point{} + 1h;
} // namespace

TEST_CASE("RL latency meter ignores everything while off", "[common]") {
    Meter meter;
    meter.RecordPresent(Ns(Start), Start + 5ms);
    meter.RecordInput(1, Start);
    meter.RecordInput(1, Start + 8ms);
    REQUIRE(meter.Summarize().frames == 0);
    REQUIRE(meter.Summarize().reports == 0);
}

TEST_CASE("RL latency meter measures frame hold", "[common]") {
    Meter meter;
    meter.Enable(true);
    for (int i = 0; i < 99; ++i) {
        meter.RecordPresent(Ns(Start), Start + 2ms);
    }
    meter.RecordPresent(Ns(Start), Start + 12ms);
    meter.RecordPresent(0, Start);               // Unknown queue time.
    meter.RecordPresent(Ns(Start), Start - 1ms); // Clock went backwards.

    const auto lag = meter.Summarize();
    REQUIRE(lag.frames == 100);
    REQUIRE(lag.hold_mean_ms == Approx(2.1));
    REQUIRE(lag.hold_worst_ms == Approx(12.0));

    meter.Enable(true);
    REQUIRE(meter.Summarize().frames == 0);
}

TEST_CASE("RL latency meter finds the controller report interval", "[common]") {
    Meter meter;
    meter.Enable(true);
    auto now = Start;
    for (int i = 0; i < 40; ++i) {
        // Each report arrives as several events at nearly the same moment.
        meter.RecordInput(7, now);
        meter.RecordInput(7, now + 20us);
        meter.RecordInput(7, now + 40us);
        now += i == 20 ? 3s : 15ms; // One pause, which must not count as a slow report.
    }
    const auto lag = meter.Summarize();
    REQUIRE(lag.reports == 38);
    REQUIRE(lag.report_ms == Approx(15.0));
}

TEST_CASE("RL latency meter follows one controller at a time", "[common]") {
    Meter meter;
    meter.Enable(true);
    for (int i = 0; i < 10; ++i) {
        meter.RecordInput(1, Start + i * 8ms);
        meter.RecordInput(2, Start + i * 8ms + 3ms);
    }
    REQUIRE(meter.Summarize().report_ms == Approx(8.0));
    // The second controller takes over once the first has gone quiet.
    for (int i = 0; i < 10; ++i) {
        meter.RecordInput(2, Start + 1s + i * 4ms);
    }
    REQUIRE(meter.Summarize().report_ms == Approx(4.0));
}

TEST_CASE("RL latency meter skips frames that waited through a pause", "[common]") {
    Meter meter;
    meter.Enable(true);
    meter.Resume(Start + 10s);
    meter.RecordPresent(Ns(Start), Start + 10s + 1ms);
    REQUIRE(meter.Summarize().frames == 0);
    meter.RecordPresent(Ns(Start + 10s), Start + 10s + 3ms);
    REQUIRE(meter.Summarize().frames == 1);
    REQUIRE(meter.Summarize().hold_mean_ms == Approx(3.0));
}
