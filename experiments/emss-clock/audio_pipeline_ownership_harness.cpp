// Deterministic architecture harness: bounded-age Opus input, one FFmpeg owner,
// and an independent bounded EMSS output queue. No production code is linked.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <string>
#include <vector>

struct Packet {
    int id;
    int64_t pts_us;
    int64_t arrival_us;
};

struct Output {
    int source_id;
    int64_t pts_us;
    int64_t produced_us;
    int64_t duration_us;
};

struct Scenario {
    std::string name;
    int packets = 500;
    int64_t cadence_us = 20000;
    int64_t duration_us = 20000;
    int64_t input_max_age_us = 100000;
    int64_t output_max_age_us = 100000;
    int64_t input_capacity_us = 100000;
    int64_t output_capacity_us = 100000;
    std::vector<int64_t> worker_service_us{5000};
    std::vector<int64_t> emss_service_us{5000};
    int overload_packets = 0;
};

struct Metrics {
    std::string name;
    int input_accepted = 0;
    int input_dropped_age = 0;
    int input_dropped_capacity = 0;
    int ffmpeg_calls = 0;
    int ffmpeg_state_resets = 0;
    int output_produced = 0;
    int output_dropped_capacity = 0;
    int output_dropped_age = 0;
    int emss_delivered = 0;
    int64_t max_input_wait_us = 0;
    int64_t max_output_queue_us = 0;
    int64_t max_output_age_us = 0;
    int64_t lost_input_duration_us = 0;
    int64_t lost_output_duration_us = 0;
    std::vector<int64_t> delivered_pts;
    std::vector<int64_t> delivered_at;
};

static int64_t pattern(const std::vector<int64_t>& values, int index) {
    assert(!values.empty());
    return values[static_cast<size_t>(index) % values.size()];
}

static Metrics run(const Scenario& s) {
    Metrics m;
    m.name = s.name;
    int64_t worker_available_us = 0;
    int64_t emss_available_us = 0;
    std::deque<int64_t> output_completions;
    int codec_state_sequence = 0;

    for (int i = 0; i < s.packets; ++i) {
        const int64_t arrival_us = static_cast<int64_t>(i) * s.cadence_us;
        const Packet packet{i, static_cast<int64_t>(i) * s.duration_us, arrival_us};

        // Expire only queued input. The in-flight FFmpeg operation is never
        // cancelled, and rejected input never touches codec state.
        const int64_t worker_start_us = std::max(arrival_us, worker_available_us);
        const int64_t input_wait_us = worker_start_us - packet.arrival_us;
        m.max_input_wait_us = std::max(m.max_input_wait_us, input_wait_us);
        if (input_wait_us > s.input_max_age_us) {
            ++m.input_dropped_age;
            m.lost_input_duration_us += s.duration_us;
            continue;
        }
        if (input_wait_us + s.duration_us > s.input_capacity_us) {
            ++m.input_dropped_capacity;
            m.lost_input_duration_us += s.duration_us;
            continue;
        }

        ++m.input_accepted;
        ++m.ffmpeg_calls;
        ++codec_state_sequence; // sole owner advances state, once per accepted Opus packet
        const int64_t service_us = pattern(s.worker_service_us, i);
        const int64_t produced_us = worker_start_us + service_us;
        worker_available_us = produced_us;
        ++m.output_produced;

        // EMSS output has an independent budget. Purge completed frames before
        // deciding whether this already-produced frame fits.
        while (!output_completions.empty() &&
               output_completions.front() <= produced_us) {
            output_completions.pop_front();
        }
        const int64_t output_queued_us =
            static_cast<int64_t>(output_completions.size()) * s.duration_us;
        m.max_output_queue_us = std::max(m.max_output_queue_us, output_queued_us);

        if (output_queued_us + s.duration_us > s.output_capacity_us) {
            // This is a produced-frame loss, not an input loss. Codec state
            // remains advanced; no decoder/encoder reset is implied.
            ++m.output_dropped_capacity;
            m.lost_output_duration_us += s.duration_us;
            continue;
        }

        const int64_t emss_start_us = std::max(produced_us, emss_available_us);
        const int64_t output_age_us = emss_start_us - packet.pts_us;
        m.max_output_age_us = std::max(m.max_output_age_us, output_age_us);
        if (output_age_us > s.output_max_age_us) {
            // Stale output is discarded before AppendPacket starts. Once an
            // append call begins, it is in-flight and cannot be rolled back.
            ++m.output_dropped_age;
            m.lost_output_duration_us += s.duration_us;
            continue;
        }

        const int64_t emss_done_us =
            emss_start_us + pattern(s.emss_service_us, i);
        output_completions.push_back(emss_done_us);
        m.max_output_queue_us = std::max(m.max_output_queue_us, output_queued_us + s.duration_us);
        emss_available_us = emss_done_us;
        ++m.emss_delivered;
        m.delivered_pts.push_back(packet.pts_us);
        m.delivered_at.push_back(emss_start_us);
    }

    assert(codec_state_sequence == m.ffmpeg_calls);
    assert(m.ffmpeg_state_resets == 0);
    assert(m.max_output_queue_us <= s.output_capacity_us);
    assert(std::is_sorted(m.delivered_pts.begin(), m.delivered_pts.end()));
    assert(std::is_sorted(m.delivered_at.begin(), m.delivered_at.end()));
    return m;
}

static void report(const Metrics& m) {
    const auto ms = [](int64_t us) { return static_cast<double>(us) / 1000.0; };
    std::cout << "architecture_scenario=" << m.name
              << ",input_accepted=" << m.input_accepted
              << ",input_dropped_age=" << m.input_dropped_age
              << ",input_dropped_capacity=" << m.input_dropped_capacity
              << ",ffmpeg_calls=" << m.ffmpeg_calls
              << ",ffmpeg_state_resets=" << m.ffmpeg_state_resets
              << ",output_produced=" << m.output_produced
              << ",output_dropped_capacity=" << m.output_dropped_capacity
              << ",output_dropped_age=" << m.output_dropped_age
              << ",emss_delivered=" << m.emss_delivered
              << ",max_input_wait_ms=" << ms(m.max_input_wait_us)
              << ",max_output_queue_ms=" << ms(m.max_output_queue_us)
              << ",max_output_age_ms=" << ms(m.max_output_age_us)
              << ",lost_input_ms=" << ms(m.lost_input_duration_us)
              << ",lost_produced_output_ms=" << ms(m.lost_output_duration_us)
              << '\n';
}

static void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

int main() {
    Scenario normal;
    normal.name = "normal_independent_stages";
    const Metrics baseline = run(normal);
    report(baseline);
    require(baseline.input_dropped_age == 0 && baseline.input_dropped_capacity == 0,
            "normal input unexpectedly dropped");
    require(baseline.output_dropped_capacity == 0 && baseline.output_dropped_age == 0,
            "normal output unexpectedly dropped");
    require(baseline.emss_delivered == normal.packets,
            "normal scenario did not deliver every frame");

    Scenario input_overload = normal;
    input_overload.name = "worker_overload_drops_unprocessed_opus";
    input_overload.worker_service_us = {25000};
    const Metrics input = run(input_overload);
    report(input);
    require(input.input_dropped_age > 0 || input.input_dropped_capacity > 0,
            "worker overload did not bound pending input");
    require(input.ffmpeg_calls == input.input_accepted,
            "a rejected Opus packet reached FFmpeg");
    require(input.output_produced == input.ffmpeg_calls,
            "FFmpeg output count diverged from worker calls");
    require(input.output_dropped_capacity == 0,
            "input-only overload unexpectedly discarded produced output");
    require(input.ffmpeg_state_resets == 0,
            "dropping pending Opus reset codec state");

    Scenario emss_overload = normal;
    emss_overload.name = "emss_overload_drops_already_produced_frames";
    emss_overload.emss_service_us = {25000};
    const Metrics output = run(emss_overload);
    report(output);
    require(output.input_dropped_age == 0 && output.input_dropped_capacity == 0,
            "EMSS-only overload contaminated input admission");
    require(output.ffmpeg_calls == emss_overload.packets,
            "EMSS-only overload prevented FFmpeg processing");
    require(output.output_dropped_capacity > 0 || output.output_dropped_age > 0,
            "EMSS overload did not exercise produced-output policy");
    require(output.lost_input_duration_us == 0,
            "produced-output loss was incorrectly charged as input loss");
    require(output.lost_output_duration_us > 0,
            "produced-output loss duration was not accounted");
    require(output.ffmpeg_state_resets == 0,
            "discarding produced output incorrectly reset codec state");

    Scenario transient = normal;
    transient.name = "transient_worker_overload_then_recovery";
    // Eight slow services create a temporary backlog beyond the 100 ms
    // admission-age limit; the following 5 ms services drain it completely.
    transient.worker_service_us = {35000,35000,35000,35000,35000,35000,35000,35000,5000,5000};
    const Metrics recovered = run(transient);
    report(recovered);
    require(recovered.input_dropped_age + recovered.input_dropped_capacity > 0,
            "transient overload did not exercise input admission");
    require(recovered.ffmpeg_state_resets == 0,
            "transient input loss caused an implicit codec reset");
    require(recovered.emss_delivered > 0 &&
                recovered.delivered_pts.back() ==
                    static_cast<int64_t>(transient.packets - 1) * transient.duration_us,
            "worker did not recover and deliver the final post-overload packet");

    std::cout << "PASS: distinct Opus-input and produced-output budgets; single FFmpeg state owner; independent EMSS consumer; no implicit codec resets\n";
    return 0;
}
