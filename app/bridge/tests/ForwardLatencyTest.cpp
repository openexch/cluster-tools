// ForwardLatencyTest: the O3 anomaly bounds (negative, > 1 h, non-positive timestamps) and its unit.
#include "doctest/doctest.h"

#include "BridgeSnapshot.h"

using namespace cluster_tools::app::bridge;

TEST_CASE("ForwardLatencyTest.anomalyBounds")
{
    LatencyHistogram h;
    std::uint64_t anomalies = 0;
    // both inputs in epoch microseconds; the histogram is in ms
    CHECK(recordForwardLatency(h, anomalies, 10'000'000, 9'990'000));
    CHECK(h.count == 1);
    CHECK(h.sumMs == 10);
    const bool futureRefused = !recordForwardLatency(h, anomalies, 10'000'000, 10'000'001);
    CHECK(futureRefused); // LATENCY_RECORDS_GARBAGE RED
    CHECK_FALSE(recordForwardLatency(h, anomalies, 10'000'000'000'000, 10'000'000'000'000 - 3'600'000'001)); // > 1 h
    CHECK_FALSE(recordForwardLatency(h, anomalies, 10'000'000, 0));
    CHECK(anomalies == 3);
    CHECK(h.count == 1);
    CHECK(recordForwardLatency(h, anomalies, 10'000'000'000'000, 10'000'000'000'000 - 3'600'000'000)); // exactly 1 h is kept
    CHECK(h.buckets[LatencyHistogram::BOUNDS] == 1); // +Inf
}

TEST_CASE("ForwardLatencyTest.isMicroseconds")
{
    // The ME stamps its trades in epoch microseconds (ME journal v2 clusterTimeUs). A sample 2500 us old is 2 ms in
    // the histogram; a trade time read as milliseconds against the microsecond clock is a 1000x older trade, more than
    // an hour: an anomaly, never a sample.
    LatencyHistogram h;
    std::uint64_t anomalies = 0;
    const std::int64_t nowUs = 1'700'000'000'000'000LL;
    CHECK(recordForwardLatency(h, anomalies, nowUs, nowUs - 2'500));
    CHECK(h.sumMs == 2);
    CHECK(h.buckets[1] == 1); // le 2 ms
    CHECK_FALSE(recordForwardLatency(h, anomalies, nowUs, nowUs / 1000));
    CHECK(anomalies == 1);
    CHECK(h.count == 1);
}
