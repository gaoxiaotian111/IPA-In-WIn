// Translates every function of a .metallib to DXIL and reports what is not
// supported. Development check for the translator, see native/README.md.
//   metallib-tool FILE [--dump DIRECTORY INDEX] [--step N] [--time]
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "air_to_dxil.h"
#include "dxil_assembler.h"
#include "metallib.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

using namespace ipa;
int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: metallib-tool FILE [--dump DIRECTORY INDEX] [--step N]\n"); return 2; }
    std::string dump;
    size_t only = SIZE_MAX, step = 1;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--dump") && i + 2 < argc) { dump = argv[i + 1]; only = std::stoull(argv[i + 2]); i += 2; }
        else if (!std::strcmp(argv[i], "--step") && i + 1 < argc) step = std::stoull(argv[++i]);
    }
    try {
        std::ifstream in(std::filesystem::u8path(argv[1]), std::ios::binary);
        const std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), {}};
        const auto functions = read_metal_library(file);
        std::mutex mutex;
        std::map<std::string, std::pair<size_t, size_t>> failures; // message: count, first index
        std::atomic<size_t> next = 0, passed = 0, bytes = 0;
        std::atomic<long long> translate_us = 0, assemble_us = 0, slowest = 0;
        const auto work = [&] {
            for (size_t i; (i = next.fetch_add(step)) < functions.size();) {
                if (only != SIZE_MAX && i != only) continue;
                try {
                    const auto t0 = std::chrono::steady_clock::now();
                    auto module = air::parse_module(std::span(file).subspan(size_t(functions[i].offset), size_t(functions[i].size)));
                    air::TranslateOptions options;
                    options.threadgroup = {8, 8, 1};
                    options.partial_groups = true;
                    // Without its vertex function, take the inputs of the fragment function itself.
                    std::vector<air::Varying> varyings;
                    if (functions[i].type == 2) varyings = air::fragment_inputs(module);
                    options.vertex_outputs = &varyings;
                    const auto result = air::translate(module, options);
                    const auto t1 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".ll"), std::ios::binary) << result.text;
                    const auto dxil = assemble_dxil(result.text);
                    const auto t2 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".dxil"), std::ios::binary)
                        .write(reinterpret_cast<const char*>(dxil.data()), std::streamsize(dxil.size()));
                    const auto us = [](auto d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
                    translate_us += us(t1 - t0); assemble_us += us(t2 - t1); bytes += dxil.size(); ++passed;
                    auto previous = slowest.load();
                    while (previous < us(t2 - t0) && !slowest.compare_exchange_weak(previous, us(t2 - t0))) {}
                } catch (const std::exception& e) {
                    std::string text = e.what();
                    if (only == SIZE_MAX && text.size() > 400) text.resize(400);
                    // Value names differ between functions with the same problem.
                    if (only == SIZE_MAX) for (size_t k = text.find("%v"); k != std::string::npos; k = text.find("%v", k + 2))
                        while (k + 2 < text.size() && std::isdigit(static_cast<unsigned char>(text[k + 2]))) text.erase(k + 2, 1);
                    std::lock_guard lock(mutex);
                    auto& row = failures.try_emplace(text, 0, i).first->second;
                    ++row.first;
                }
            }
        };
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::thread> threads;
        for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency()); ++i) threads.emplace_back(work);
        for (auto& t : threads) t.join();
        std::vector<std::pair<std::pair<size_t, size_t>, std::string>> rows;
        size_t failed = 0;
        for (auto& [text, row] : failures) { rows.push_back({row, text}); failed += row.first; }
        std::sort(rows.rbegin(), rows.rend());
        for (const auto& [row, text] : rows) std::printf("%zu x, first %zu %s: %s\n", row.first, row.second, functions[row.second].name.c_str(), text.c_str());
        std::printf("%zu of %zu translated, %zu failed, %.1f s, %.1f MB DXIL, per function %.2f ms translate + %.2f ms assemble, slowest %.1f ms\n",
            passed.load(), passed.load() + failed, failed, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), bytes / 1e6,
            translate_us / 1000.0 / std::max<size_t>(1, passed), assemble_us / 1000.0 / std::max<size_t>(1, passed), slowest / 1000.0);
        return failed ? 1 : 0;
    } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 2; }
}
