// Host-side deterministic model for the FFmpeg-only EMSS audio decoupling design.
// It models pipeline latency separately from service throughput. It does not execute FFmpeg
// or Samsung EMSS; it verifies queue-budget, ordering, no-prebuffer and isolation invariants.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

struct Config {
    std::string name;
    int64_t packet_period_us = 20000;
    int64_t packet_duration_us = 20000;
    int64_t budget_us = 100000;
    int64_t ffmpeg_service_us = 1000;
    int64_t append_service_us = 0;
    int64_t callback_cost_us = 50;
    int packet_count = 500;
    std::vector<int64_t> latency_us;
};

struct Result {
    std::string name;
    int accepted = 0;
    int dropped = 0;
    int64_t max_pending_us = 0;
    int64_t first_delivery_offset_us = -1;
    int64_t last_delivery_offset_us = 0;
    int64_t max_callback_cost_us = 0;
    std::vector<int64_t> delivered_at_us;
    std::vector<int64_t> delivered_pts_us;
    std::vector<int64_t> video_submit_us;
};

static Result run(const Config& c) {
    Result r;
    r.name = c.name;
    int64_t pending_us = 0;
    int64_t ffmpeg_available_us = 0;
    int64_t emss_available_us = 0;
    std::vector<std::pair<int64_t, int64_t>> completions;
    completions.reserve(static_cast<size_t>(c.packet_count));

    for (int i = 0; i < c.packet_count; ++i) {
        const int64_t arrival_us = static_cast<int64_t>(i) * c.packet_period_us;
        const int64_t pts_us = static_cast<int64_t>(i) * c.packet_duration_us;

        // Video is deliberately independent: its submission timeline is unchanged.
        r.video_submit_us.push_back(arrival_us);

        // Retire audio packets already accepted by EMSS before admitting this one.
        std::sort(completions.begin(), completions.end());
        auto it = completions.begin();
        while (it != completions.end() && it->first <= arrival_us) {
            pending_us -= it->second;
            it = completions.erase(it);
        }

        // This is the RTP/FEC callback's only bounded work: copy/enqueue or drop.
        r.max_callback_cost_us = std::max(r.max_callback_cost_us, c.callback_cost_us);
        if (pending_us + c.packet_duration_us > c.budget_us) {
            ++r.dropped; // Reject newest without waiting; never block the receive/FEC thread.
            continue;
        }
        pending_us += c.packet_duration_us;
        r.max_pending_us = std::max(r.max_pending_us, pending_us);
        ++r.accepted;

        const int64_t latency = c.latency_us.empty()
            ? 0
            : c.latency_us[static_cast<size_t>(i) % c.latency_us.size()];
        assert(latency >= 0);

        // FFmpeg's output latency and its sustainable service interval are distinct.
        // The worker preserves FIFO order and can accept a new packet every service interval.
        const int64_t ffmpeg_service_done_us =
            std::max(arrival_us, ffmpeg_available_us) + c.ffmpeg_service_us;
        ffmpeg_available_us = ffmpeg_service_done_us;
        const int64_t ffmpeg_done_us = std::max(
            arrival_us + latency, ffmpeg_service_done_us);

        // AppendPacket may itself be slow. Its independent consumer cannot block RTP/FEC
        // or the FFmpeg worker; its backlog is included in the same pending-audio budget.
        const int64_t append_done_us =
            std::max(ffmpeg_done_us, emss_available_us) + c.append_service_us;
        emss_available_us = append_done_us;
        completions.emplace_back(append_done_us, c.packet_duration_us);

        const int64_t offset_us = append_done_us - arrival_us;
        if (r.first_delivery_offset_us < 0) r.first_delivery_offset_us = offset_us;
        r.last_delivery_offset_us = offset_us;
        r.delivered_at_us.push_back(append_done_us);
        r.delivered_pts_us.push_back(pts_us);
    }

    std::sort(completions.begin(), completions.end());
    for (const auto& completion : completions) pending_us -= completion.second;
    assert(pending_us == 0);
    return r;
}

static void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

static void report(const Result& r) {
    std::cout << "scenario=" << r.name
              << ",accepted=" << r.accepted
              << ",dropped=" << r.dropped
              << ",max_pending_ms=" << (r.max_pending_us / 1000.0)
              << ",first_delivery_offset_ms=" << (r.first_delivery_offset_us / 1000.0)
              << ",last_delivery_offset_ms=" << (r.last_delivery_offset_us / 1000.0)
              << ",callback_cost_us=" << r.max_callback_cost_us << '\n';
}

// Model the existing no-FFmpeg passthrough as a direct path: no new queue,
// worker, prebuffer or scheduler delay is introduced by this experiment.
static Result runPassthrough(const Config& c) {
    Result r;
    r.name = "no_ffmpeg_passthrough_bypass";
    for (int i = 0; i < c.packet_count; ++i) {
        const int64_t arrival_us = static_cast<int64_t>(i) * c.packet_period_us;
        r.video_submit_us.push_back(arrival_us);
        r.delivered_at_us.push_back(arrival_us);
        r.delivered_pts_us.push_back(static_cast<int64_t>(i) * c.packet_duration_us);
        ++r.accepted;
    }
    r.first_delivery_offset_us = 0;
    r.last_delivery_offset_us = 0;
    return r;
}

int main() {
    Config passthroughConfig;
    passthroughConfig.packet_count = 500;
    const Result passthrough = runPassthrough(passthroughConfig);
    report(passthrough);
    require(passthrough.dropped == 0, "no-FFmpeg path unexpectedly dropped audio");
    require(passthrough.max_pending_us == 0, "no-FFmpeg path used the FFmpeg queue budget");
    require(passthrough.first_delivery_offset_us == 0,
            "no-FFmpeg path acquired an artificial queue delay");

    Config base;
    base.name = "fixed_5ms";
    base.packet_count = 500;
    base.latency_us = {5000};
    const Result five_ms = run(base);
    report(five_ms);

    Config twelve = base;
    twelve.name = "fixed_12ms";
    twelve.latency_us = {12000};
    const Result twelve_ms = run(twelve);
    report(twelve_ms);

    Config thirty_five = base;
    thirty_five.name = "fixed_35ms";
    thirty_five.latency_us = {35000};
    const Result thirty_five_ms = run(thirty_five);
    report(thirty_five_ms);

    for (const Result* r : {&five_ms, &twelve_ms, &thirty_five_ms}) {
        require(r->dropped == 0, r->name + " unexpectedly dropped audio");
        require(r->max_pending_us <= 100000, r->name + " exceeded 100 ms budget");
        require(r->accepted == base.packet_count, r->name + " lost accepted packets");
        require(r->delivered_pts_us.size() == r->delivered_at_us.size(),
                r->name + " PTS/delivery count mismatch");
        require(std::is_sorted(r->delivered_pts_us.begin(), r->delivered_pts_us.end()),
                r->name + " changed audio packet order");
    }
    require(five_ms.first_delivery_offset_us == 5000,
            "5 ms fixed processing latency was not reflected in delivery offset");
    require(twelve_ms.first_delivery_offset_us == 12000,
            "12 ms fixed processing latency was not reflected in delivery offset");
    require(thirty_five_ms.first_delivery_offset_us == 35000,
            "35 ms fixed processing latency was not reflected in delivery offset");

    Config jitter = base;
    jitter.name = "variable_latency_under_budget";
    jitter.latency_us = {12000, 18000, 27000, 42000, 16000, 9000, 33000, 14000};
    const Result jittered = run(jitter);
    report(jittered);
    require(jittered.dropped == 0, "bounded latency variation unexpectedly dropped audio");
    require(jittered.max_pending_us <= 100000, "jitter scenario exceeded budget");

    Config spike = base;
    spike.name = "single_140ms_spike";
    spike.latency_us = std::vector<int64_t>(spike.packet_count, 12000);
    spike.latency_us[100] = 140000;
    const Result spiked = run(spike);
    report(spiked);
    require(spiked.max_pending_us <= 100000, "spike scenario exceeded budget");
    require(spiked.dropped > 0, "over-budget spike did not exercise bounded drop policy");

    Config slow_ffmpeg = base;
    slow_ffmpeg.name = "sustained_ffmpeg_overload";
    slow_ffmpeg.latency_us = {5000};
    slow_ffmpeg.ffmpeg_service_us = 25000; // slower than 20 ms packet cadence
    const Result overloaded = run(slow_ffmpeg);
    report(overloaded);
    require(overloaded.max_pending_us <= 100000, "FFmpeg overload exceeded budget");
    require(overloaded.dropped > 0, "sustained FFmpeg overload did not apply bounded admission");

    Config slow_emss = base;
    slow_emss.name = "sustained_emss_append_backpressure";
    slow_emss.latency_us = {5000};
    slow_emss.append_service_us = 25000;
    const Result append_overloaded = run(slow_emss);
    report(append_overloaded);
    require(append_overloaded.max_pending_us <= 100000, "EMSS backlog exceeded budget");
    require(append_overloaded.dropped > 0, "slow EMSS append did not exercise bounded output queue");

    // Audio stalls/backpressure must not alter the independent video submission timeline.
    for (const Result* r : {&passthrough, &twelve_ms, &jittered, &spiked, &overloaded, &append_overloaded}) {
        require(r->video_submit_us == five_ms.video_submit_us,
                r->name + " altered video submission timing");
    }

    std::cout << "PASS: fixed latency, variable latency, bounded queues, no prebuffer, "
                 "non-blocking admission model, FIFO PTS order and video isolation\n";
    return 0;
}
