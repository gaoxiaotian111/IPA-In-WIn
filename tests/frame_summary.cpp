// Standalone CPU regression. Feed known QPC acceptance times, without a swap chain.
#include "../native/src/frame_summary.h"
#include <string>

int main() {
    FILE* output = std::tmpfile();
    if (!output) return 1;
    ipa::FrameSummary summary;
    int64_t now = 2000000;
    summary.record(output, false, now, 900, 1000000);
    for (int i = 1; i <= 100; ++i) {
        now += i * 1000;
        summary.record(output, true, now, i, 1000000);
    }
    now += 150000;
    summary.record(output, false, now, 888, 1000000);
    summary.finish(output);
    summary.finish(output);
    summary.record(output, true, now + 5000001, 999, 1000000);

    ipa::FrameSummary capped;
    for (int i = 0; i < 1026; ++i) capped.record(output, true, 100 + i, 3, 50);
    capped.finish(output);

    std::rewind(output);
    std::string result;
    char line[512];
    while (std::fgets(line, sizeof line, output)) result += line;
    std::fclose(output);
    const char* expected[] = {
        "source=UIWindow runner_start_to_accept_us=1000000 present_work_us=900",
        "source=CAMetalLayer runner_start_to_accept_us=1001000 present_work_us=1",
        "intervals=100 p50_us=50000 p95_us=95000 p99_us=99000 max_us=100000 over50ms=50 over100ms=0 max_previous_source=CAMetalLayer max_present_work_us=100",
        "intervals=1 p50_us=150000 p95_us=150000 p99_us=150000 max_us=150000 over50ms=1 over100ms=1 max_previous_source=CAMetalLayer max_present_work_us=888",
        "source=CAMetalLayer runner_start_to_accept_us=50",
        "intervals=1024 p50_us=1 p95_us=1 p99_us=1 max_us=1",
        "window_start_qpc_us=1124 window_end_qpc_us=1125 intervals=1"
    };
    if (std::count(result.begin(), result.end(), '\n') != std::size(expected)) return 2;
    for (const char* field : expected) {
        if (result.find(field) == std::string::npos) {
            std::fprintf(stderr, "missing fields: %s\n", field);
            return 3;
        }
    }
    std::puts("frame_summary: first frames, percentiles, long gaps, transitions, capped windows and exit tail passed");
}
