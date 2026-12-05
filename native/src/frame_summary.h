#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace ipa {

// DXGI acceptance timestamps use QPC microseconds. Each gap belongs to
// the source that ended it, including transitions to/from UIKit overlays.
class FrameSummary {
    struct Group {
        std::array<int64_t, 1024> gaps{};
        size_t count = 0;
        int64_t maximum = -1, work = 0;
        bool previous_metal = false;
        unsigned over50 = 0, over100 = 0;
    };
    Group groups_[2];
    bool seen_[2]{}, previous_metal_ = false, finished_ = false;
    int64_t previous_ = 0, window_start_ = 0;
    std::mutex mutex_;

    static const char* source(bool metal) { return metal ? "CAMetalLayer" : "UIWindow"; }
    void flush(FILE* log, int64_t now) {
        for (unsigned i = 0; i < 2; ++i) {
            auto& g = groups_[i];
            if (!g.count) continue;
            std::sort(g.gaps.begin(), g.gaps.begin() + g.count);
            const auto percentile = [&](unsigned p) { return g.gaps[(g.count*p + 99)/100 - 1]; };
            std::fprintf(log, "[frame-summary] source=%s window_start_qpc_us=%lld window_end_qpc_us=%lld intervals=%zu p50_us=%lld p95_us=%lld p99_us=%lld max_us=%lld over50ms=%u over100ms=%u max_previous_source=%s max_present_work_us=%lld\n",
                source(i != 0), static_cast<long long>(window_start_), static_cast<long long>(now), g.count,
                static_cast<long long>(percentile(50)), static_cast<long long>(percentile(95)),
                static_cast<long long>(percentile(99)), static_cast<long long>(g.maximum),
                g.over50, g.over100, source(g.previous_metal), static_cast<long long>(g.work));
            g.count = g.over50 = g.over100 = 0;
            g.maximum = -1;
        }
        window_start_ = now;
    }
public:
    void record(FILE* log, bool metal, int64_t accepted, int64_t work, int64_t launch) {
        std::lock_guard lock(mutex_);
        if (finished_) return;
        if (!seen_[metal]) {
            std::fprintf(log, "[frame-first] source=%s runner_start_to_accept_us=%lld present_work_us=%lld\n",
                source(metal), static_cast<long long>(accepted-launch), static_cast<long long>(work));
            seen_[metal] = true;
        }
        if (!previous_) window_start_ = accepted;
        else {
            auto& g = groups_[metal];
            const auto gap = accepted - previous_;
            g.gaps[g.count++] = gap;
            g.over50 += gap > 50000;
            g.over100 += gap > 100000;
            if (gap > g.maximum) {
                g.maximum = gap;
                g.work = work;
                g.previous_metal = previous_metal_;
            }
            if (accepted - window_start_ >= 5000000 || g.count == g.gaps.size()) flush(log, accepted);
        }
        previous_ = accepted;
        previous_metal_ = metal;
    }
    void finish(FILE* log) {
        std::lock_guard lock(mutex_);
        flush(log, previous_);
        finished_ = true;
    }
};
} // namespace ipa
