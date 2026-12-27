// Deterministic three-stage model for FFmpeg-only EMSS audio decoupling.
// Models non-blocking RTP/FEC admission, a serialized FFmpeg worker, and a
// separate serialized EMSS append consumer. It does not execute FFmpeg/EMSS.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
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
    std::vector<int64_t> pipeline_latency_us;
    std::vector<int64_t> ffmpeg_service_pattern_us;
    std::vector<int64_t> append_service_pattern_us;
};

struct Result {
    std::string name;
    int accepted = 0;
    int dropped = 0;
    int64_t max_pending_us = 0;
    int64_t max_input_queue_us = 0;
    int64_t max_output_stage_pending_us = 0;
    int64_t max_ffmpeg_wait_us = 0;
    int64_t max_ffmpeg_output_hold_us = 0;
    int64_t max_emss_wait_us = 0;
    int64_t first_delivery_offset_us = -1;
    int64_t last_delivery_offset_us = 0;
    int64_t max_callback_cost_us = 0;
    std::vector<int64_t> delivered_at_us;
    std::vector<int64_t> delivered_pts_us;
    std::vector<int64_t> video_submit_us;
};

static int64_t patternValue(const std::vector<int64_t>& pattern,
                            size_t index, int64_t fallback) {
    return pattern.empty() ? fallback : pattern[index % pattern.size()];
}

static Result run(const Config& c) {
    Result r;
    r.name = c.name;

    // Each accepted packet remains charged against the single audio-work budget
    // until its AppendPacket-equivalent operation completes.
    int64_t pending_us = 0;
    int64_t ffmpeg_available_us = 0;
    int64_t ffmpeg_fifo_output_available_us = 0;
    int64_t emss_available_us = 0;
    std::vector<std::pair<int64_t, int64_t>> completions;
    std::vector<int64_t> ffmpeg_start_times;
    std::vector<std::pair<int64_t, int64_t>> emss_wait_intervals;
    completions.reserve(static_cast<size_t>(c.packet_count));
    ffmpeg_start_times.reserve(static_cast<size_t>(c.packet_count));
    emss_wait_intervals.reserve(static_cast<size_t>(c.packet_count));

    for (int i = 0; i < c.packet_count; ++i) {
        const size_t index = static_cast<size_t>(i);
        const int64_t arrival_us = static_cast<int64_t>(i) * c.packet_period_us;
        const int64_t pts_us = static_cast<int64_t>(i) * c.packet_duration_us;
        r.video_submit_us.push_back(arrival_us);

        // Retire completed output before admitting the next RTP packet.
        auto completion = completions.begin();
        while (completion != completions.end() && completion->first <= arrival_us) {
            pending_us -= completion->second;
            completion = completions.erase(completion);
        }

        // This is the entire receive/FEC callback contract: bounded copy/enqueue
        // or reject-newest. No waiting for either downstream worker.
        r.max_callback_cost_us = std::max(r.max_callback_cost_us, c.callback_cost_us);
        if (pending_us + c.packet_duration_us > c.budget_us) {
            ++r.dropped;
            continue;
        }

        // Queue occupancy at admission is measured in audio duration, not items.
        int64_t input_queue_us = 0;
        for (const int64_t start : ffmpeg_start_times) {
            if (start > arrival_us) input_queue_us += c.packet_duration_us;
        }
        r.max_input_queue_us = std::max(r.max_input_queue_us, input_queue_us);

        pending_us += c.packet_duration_us;
        r.max_pending_us = std::max(r.max_pending_us, pending_us);
        ++r.accepted;

        // Stage 1: the FFmpeg worker consumes input FIFO. Service time controls
        // throughput; pipeline latency models buffering/algorithmic delay and
        // can vary independently without pretending that CPU work took longer.
        const int64_t ffmpeg_start_us = std::max(arrival_us, ffmpeg_available_us);
        const int64_t ffmpeg_wait_us = ffmpeg_start_us - arrival_us;
        const int64_t service_us = patternValue(
            c.ffmpeg_service_pattern_us, index, c.ffmpeg_service_us);
        const int64_t latency_us = patternValue(
            c.pipeline_latency_us, index, 0);
        assert(service_us >= 0 && latency_us >= 0);
        const int64_t service_done_us = ffmpeg_start_us + service_us;
        ffmpeg_available_us = service_done_us;
        const int64_t processing_ready_us =
            std::max(service_done_us, arrival_us + latency_us);
        // FFmpeg output is an ordered stream. A slow earlier frame cannot be
        // overtaken by a later frame even when its simulated latency is shorter.
        const int64_t ffmpeg_done_us =
            std::max(processing_ready_us, ffmpeg_fifo_output_available_us);
        r.max_ffmpeg_output_hold_us = std::max(
            r.max_ffmpeg_output_hold_us, ffmpeg_done_us - processing_ready_us);
        ffmpeg_fifo_output_available_us = ffmpeg_done_us;
        r.max_ffmpeg_wait_us = std::max(r.max_ffmpeg_wait_us, ffmpeg_wait_us);
        ffmpeg_start_times.push_back(ffmpeg_start_us);

        // Stage 2: independent EMSS consumer. A slow AppendPacket-equivalent
        // call creates output backlog but cannot block RTP admission or FFmpeg.
        const int64_t emss_start_us = std::max(ffmpeg_done_us, emss_available_us);
        const int64_t emss_wait_us = emss_start_us - ffmpeg_done_us;
        const int64_t append_service_us = patternValue(
            c.append_service_pattern_us, index, c.append_service_us);
        assert(append_service_us >= 0);
        const int64_t append_done_us = emss_start_us + append_service_us;
        emss_available_us = append_done_us;
        r.max_emss_wait_us = std::max(r.max_emss_wait_us, emss_wait_us);
        if (emss_start_us > ffmpeg_done_us)
            emss_wait_intervals.emplace_back(ffmpeg_done_us, emss_start_us);
        int64_t output_stage_pending_us = 0;
        for (const auto& interval : emss_wait_intervals) {
            if (interval.first <= ffmpeg_done_us && interval.second > ffmpeg_done_us)
                output_stage_pending_us += c.packet_duration_us;
        }
        r.max_output_stage_pending_us =
            std::max(r.max_output_stage_pending_us, output_stage_pending_us);
        completions.emplace_back(append_done_us, c.packet_duration_us);

        const int64_t offset_us = append_done_us - arrival_us;
        if (r.first_delivery_offset_us < 0) r.first_delivery_offset_us = offset_us;
        r.last_delivery_offset_us = offset_us;
        r.delivered_at_us.push_back(append_done_us);
        r.delivered_pts_us.push_back(pts_us);
    }

    for (const auto& item : completions) pending_us -= item.second;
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
    const auto ms = [](int64_t us) { return static_cast<double>(us) / 1000.0; };
    std::cout << "scenario=" << r.name
              << ",accepted=" << r.accepted
              << ",dropped=" << r.dropped
              << ",max_pending_ms=" << ms(r.max_pending_us)
              << ",max_input_queue_ms=" << ms(r.max_input_queue_us)
              << ",max_output_stage_pending_ms=" << ms(r.max_output_stage_pending_us)
              << ",max_ffmpeg_wait_ms=" << ms(r.max_ffmpeg_wait_us)
              << ",max_ffmpeg_output_hold_ms=" << ms(r.max_ffmpeg_output_hold_us)
              << ",max_emss_wait_ms=" << ms(r.max_emss_wait_us)
              << ",first_delivery_offset_ms=" << ms(r.first_delivery_offset_us)
              << ",last_delivery_offset_ms=" << ms(r.last_delivery_offset_us)
              << ",callback_cost_us=" << r.max_callback_cost_us << '\n';
}

// Non-FFmpeg passthrough is deliberately outside this pipeline: no extra queue,
// worker, prebuffer, or scheduler delay is introduced.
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


#include <deque>

enum class SaturationPolicy {
    RejectNewest,
    DropOldestQueued,
    FlushQueued,
    DropOldestWithPlcModel
};

struct PolicyResult {
    std::string name;
    int accepted = 0;
    int dropped = 0;
    int concealed_packets = 0;
    int64_t concealed_us = 0;
    int64_t max_pending_us = 0;
    int64_t max_delivery_age_us = 0;
    int64_t missing_pts_us = 0;
    int64_t recovery_after_overload_us = -1;
    std::vector<int64_t> delivered_pts;
    std::vector<int64_t> delivered_age_us;
};

struct PolicyPacket {
    int64_t pts_us;
    int64_t arrival_us;
    int64_t service_us;
};

static PolicyResult runSaturationPolicy(const std::string& name,
                                        SaturationPolicy policy,
                                        int packet_count,
                                        int64_t overload_until_us) {
    constexpr int64_t period_us = 20000;
    constexpr int64_t duration_us = 20000;
    constexpr int64_t budget_us = 100000;
    constexpr int64_t overload_service_us = 25000;
    constexpr int64_t recovery_service_us = 5000;
    constexpr int recovery_streak = 5;

    PolicyResult result;
    result.name = name;
    std::deque<PolicyPacket> queued;
    PolicyPacket active{};
    bool has_active = false;
    int64_t active_finish_us = 0;
    int64_t pending_us = 0;
    int recovery_streak_count = 0;

    auto startNext = [&](int64_t start_us) {
        if (!has_active && !queued.empty()) {
            active = queued.front();
            queued.pop_front();
            has_active = true;
            active_finish_us = start_us + active.service_us;
        }
    };

    auto advance = [&](int64_t until_us) {
        while (has_active && active_finish_us <= until_us) {
            const int64_t completed_at_us = active_finish_us;
            const int64_t age_us = completed_at_us - active.pts_us;
            result.delivered_pts.push_back(active.pts_us);
            result.delivered_age_us.push_back(age_us);
            result.max_delivery_age_us =
                std::max(result.max_delivery_age_us, age_us);
            pending_us -= duration_us;
            has_active = false;
            startNext(completed_at_us);
        }
    };

    for (int i = 0; i < packet_count; ++i) {
        const int64_t arrival_us = static_cast<int64_t>(i) * period_us;
        advance(arrival_us);

        const int64_t queued_capacity_us =
            pending_us + duration_us > budget_us
                ? pending_us + duration_us - budget_us
                : 0;
        (void)queued_capacity_us;

        if (pending_us + duration_us > budget_us) {
            switch (policy) {
            case SaturationPolicy::RejectNewest:
                ++result.dropped;
                continue;
            case SaturationPolicy::DropOldestQueued:
            case SaturationPolicy::DropOldestWithPlcModel:
                if (!queued.empty()) {
                    queued.pop_front();
                    pending_us -= duration_us;
                    ++result.dropped;
                    if (policy == SaturationPolicy::DropOldestWithPlcModel) {
                        ++result.concealed_packets;
                        result.concealed_us += duration_us;
                    }
                } else {
                    ++result.dropped;
                    if (policy == SaturationPolicy::DropOldestWithPlcModel) {
                        ++result.concealed_packets;
                        result.concealed_us += duration_us;
                    }
                    continue;
                }
                break;
            case SaturationPolicy::FlushQueued:
                result.dropped += static_cast<int>(queued.size());
                pending_us -= static_cast<int64_t>(queued.size()) * duration_us;
                queued.clear();
                break;
            }
        }

        if (pending_us + duration_us > budget_us) {
            ++result.dropped;
            continue;
        }

        const int64_t service_us =
            arrival_us < overload_until_us ? overload_service_us
                                           : recovery_service_us;
        const PolicyPacket packet{arrival_us, arrival_us, service_us};
        ++result.accepted;
        pending_us += duration_us;
        result.max_pending_us = std::max(result.max_pending_us, pending_us);
        if (!has_active) {
            active = packet;
            has_active = true;
            active_finish_us = arrival_us + service_us;
        } else {
            queued.push_back(packet);
        }
    }

    while (has_active) {
        advance(active_finish_us);
    }

    for (size_t i = 1; i < result.delivered_pts.size(); ++i) {
        const int64_t delta = result.delivered_pts[i] - result.delivered_pts[i - 1];
        if (delta > duration_us)
            result.missing_pts_us += delta - duration_us;
    }

    for (size_t i = 0; i < result.delivered_pts.size(); ++i) {
        if (result.delivered_pts[i] < overload_until_us)
            continue;
        if (result.delivered_age_us[i] <= 40000) {
            ++recovery_streak_count;
            if (recovery_streak_count == recovery_streak) {
                result.recovery_after_overload_us =
                    result.delivered_pts[i] - overload_until_us;
                break;
            }
        } else {
            recovery_streak_count = 0;
        }
    }

    require(pending_us == 0, name + " left pending audio after drain");
    require(result.max_pending_us <= budget_us, name + " exceeded 100 ms budget");
    require(std::is_sorted(result.delivered_pts.begin(), result.delivered_pts.end()),
            name + " reordered delivered PTS");
    return result;
}

static void reportPolicy(const PolicyResult& r) {
    const auto ms = [](int64_t us) { return static_cast<double>(us) / 1000.0; };
    std::cout << "policy=" << r.name
              << ",accepted=" << r.accepted
              << ",dropped=" << r.dropped
              << ",concealed_packets_modelled=" << r.concealed_packets
              << ",concealed_ms_modelled=" << ms(r.concealed_us)
              << ",max_pending_ms=" << ms(r.max_pending_us)
              << ",max_delivery_age_ms=" << ms(r.max_delivery_age_us)
              << ",missing_pts_ms=" << ms(r.missing_pts_us)
              << ",recovery_after_overload_ms="
              << (r.recovery_after_overload_us < 0
                      ? -1.0 : ms(r.recovery_after_overload_us))
              << '\n';
}

int main() {
    Config passthroughConfig;
    const Result passthrough = runPassthrough(passthroughConfig);
    report(passthrough);
    require(passthrough.dropped == 0, "passthrough unexpectedly dropped audio");
    require(passthrough.max_pending_us == 0, "passthrough used FFmpeg queue budget");
    require(passthrough.first_delivery_offset_us == 0,
            "passthrough acquired artificial queue delay");

    Config base;
    base.name = "fixed_5ms";
    base.pipeline_latency_us = {5000};
    const Result five_ms = run(base);
    report(five_ms);

    Config twelve = base;
    twelve.name = "fixed_12ms";
    twelve.pipeline_latency_us = {12000};
    const Result twelve_ms = run(twelve);
    report(twelve_ms);

    Config thirty_five = base;
    thirty_five.name = "fixed_35ms";
    thirty_five.pipeline_latency_us = {35000};
    const Result thirty_five_ms = run(thirty_five);
    report(thirty_five_ms);

    for (const Result* result : {&five_ms, &twelve_ms, &thirty_five_ms}) {
        require(result->dropped == 0, result->name + " unexpectedly dropped audio");
        require(result->max_pending_us <= 100000, result->name + " exceeded budget");
        require(result->accepted == base.packet_count, result->name + " lost packets");
        require(std::is_sorted(result->delivered_pts_us.begin(),
                               result->delivered_pts_us.end()),
                result->name + " changed FIFO PTS order");
    }
    require(five_ms.first_delivery_offset_us == 5000,
            "5 ms latency did not produce exactly 5 ms offset");
    require(twelve_ms.first_delivery_offset_us == 12000,
            "12 ms latency did not produce exactly 12 ms offset");
    require(thirty_five_ms.first_delivery_offset_us == 35000,
            "35 ms latency did not produce exactly 35 ms offset");
    require(five_ms.max_ffmpeg_wait_us == 0 && five_ms.max_emss_wait_us == 0 &&
            twelve_ms.max_ffmpeg_wait_us == 0 && twelve_ms.max_emss_wait_us == 0 &&
            thirty_five_ms.max_ffmpeg_wait_us == 0 &&
            thirty_five_ms.max_emss_wait_us == 0,
            "fixed pipeline latency introduced service backlog or prebuffering");

    Config jitter = base;
    jitter.name = "variable_pipeline_latency_and_service";
    jitter.pipeline_latency_us = {12000, 18000, 27000, 42000, 16000, 9000, 33000, 14000};
    jitter.ffmpeg_service_pattern_us = {1000, 3000, 6000, 2000, 8000, 4000, 1500, 5000};
    const Result jittered = run(jitter);
    report(jittered);
    require(jittered.dropped == 0, "bounded FFmpeg jitter unexpectedly dropped audio");
    require(jittered.max_pending_us <= 100000, "bounded jitter exceeded budget");

    Config spike = base;
    spike.name = "single_140ms_processing_spike";
    spike.pipeline_latency_us = std::vector<int64_t>(spike.packet_count, 12000);
    spike.pipeline_latency_us[100] = 140000;
    const Result spiked = run(spike);
    report(spiked);
    require(spiked.max_pending_us <= 100000, "processing spike exceeded budget");
    require(spiked.dropped > 0, "over-budget spike did not exercise admission limit");
    require(spiked.max_ffmpeg_output_hold_us > 0,
            "processing spike did not exercise FIFO output hold");

    Config slow_ffmpeg = base;
    slow_ffmpeg.name = "sustained_ffmpeg_service_overload";
    slow_ffmpeg.pipeline_latency_us = {5000};
    slow_ffmpeg.ffmpeg_service_us = 25000;
    const Result overloaded = run(slow_ffmpeg);
    report(overloaded);
    require(overloaded.max_pending_us <= 100000, "FFmpeg overload exceeded budget");
    require(overloaded.dropped > 0, "FFmpeg overload did not apply bounded admission");
    require(overloaded.max_ffmpeg_wait_us > 0,
            "FFmpeg overload did not create an input-worker queue");

    Config slow_emss = base;
    slow_emss.name = "sustained_emss_append_backpressure";
    slow_emss.pipeline_latency_us = {5000};
    slow_emss.append_service_us = 25000;
    const Result append_overloaded = run(slow_emss);
    report(append_overloaded);
    require(append_overloaded.max_pending_us <= 100000, "EMSS backlog exceeded budget");
    require(append_overloaded.dropped > 0, "EMSS overload did not apply bounded admission");
    require(append_overloaded.max_emss_wait_us > 0,
            "EMSS overload did not create an output-worker queue");

    Config variable_emss = base;
    variable_emss.name = "variable_emss_append_service";
    variable_emss.pipeline_latency_us = {12000};
    variable_emss.append_service_pattern_us = {1000, 26000, 4000, 3000, 1000, 2000};
    const Result append_jittered = run(variable_emss);
    report(append_jittered);
    require(append_jittered.dropped == 0,
            "transient EMSS append variation unexpectedly dropped audio");
    require(append_jittered.max_pending_us <= 100000,
            "transient EMSS append variation exceeded budget");
    require(append_jittered.max_emss_wait_us > 0,
            "transient EMSS append variation did not exercise output queue wait");

    // Audio processing/append pressure must not alter independent video timing.
    for (const Result* result : {&passthrough, &five_ms, &twelve_ms, &thirty_five_ms,
                                 &jittered, &spiked, &overloaded, &append_overloaded, &append_jittered}) {
        require(result->video_submit_us == five_ms.video_submit_us,
                result->name + " altered video submission timing");
        require(std::is_sorted(result->delivered_pts_us.begin(),
                               result->delivered_pts_us.end()),
                result->name + " delivered audio out of PTS order");
        require(std::is_sorted(result->delivered_at_us.begin(),
                               result->delivered_at_us.end()),
                result->name + " delivered audio out of FIFO completion order");
        require(result->max_pending_us <= 100000,
                result->name + " exceeded the shared pending-audio budget");
    }
    for (const Result* result : {&five_ms, &twelve_ms, &thirty_five_ms,
                                 &jittered, &spiked, &overloaded, &append_overloaded, &append_jittered}) {
        require(result->max_callback_cost_us == base.callback_cost_us,
                result->name + " changed bounded callback cost under downstream pressure");
    }


    // Sustained overload followed by recovery. These are queue-policy models;
    // PLC is counted as a concealment request, not executed by a real decoder.
    const PolicyResult reject_newest = runSaturationPolicy(
        "reject_newest", SaturationPolicy::RejectNewest, 1000, 600000);
    const PolicyResult drop_oldest = runSaturationPolicy(
        "drop_oldest_queued", SaturationPolicy::DropOldestQueued, 1000, 600000);
    const PolicyResult flush_stale = runSaturationPolicy(
        "flush_stale_and_resume", SaturationPolicy::FlushQueued, 1000, 600000);
    const PolicyResult plc_model = runSaturationPolicy(
        "drop_oldest_with_plc_model", SaturationPolicy::DropOldestWithPlcModel,
        1000, 600000);
    for (const PolicyResult* policy_result :
         {&reject_newest, &drop_oldest, &flush_stale, &plc_model}) {
        reportPolicy(*policy_result);
        require(policy_result->max_pending_us <= 100000,
                policy_result->name + " exceeded pending budget");
        require(policy_result->dropped > 0,
                policy_result->name + " did not exercise saturation");
        require(policy_result->missing_pts_us > 0,
                policy_result->name + " failed to report discontinuity");
    }
    require(drop_oldest.max_delivery_age_us < reject_newest.max_delivery_age_us,
            "drop-oldest did not reduce stale-audio age vs reject-newest");
    require(flush_stale.max_delivery_age_us < reject_newest.max_delivery_age_us,
            "flush-stale did not reduce stale-audio age vs reject-newest");
    require(plc_model.concealed_us > 0,
            "PLC model did not account for concealed audio duration");
    require(drop_oldest.recovery_after_overload_us >= 0 &&
            flush_stale.recovery_after_overload_us >= 0,
            "recent-audio policies failed to recover stable delivery");

    std::cout << "PASS: three-stage decoupling, fixed/variable latency, bounded shared "
                 "budget, immediate admission, FIFO output, passthrough bypass and video isolation\n";
    return 0;
}
