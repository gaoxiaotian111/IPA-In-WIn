#include "bridge.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <string>

#include "cpu.h"
#include "guest_process.h"
#if defined(_WIN32)
#include "d3d12_metal.h"
#include "metal_library.h"
#include "d3d12_surface.h"
#include "render_window.h"
#include "../guest/shim/audio_bridge.h"
#include "vendor_identifier.h"
#include "keychain.h"
#include "certificate_trust.h"
#include "../guest/shim/service_bridge.h"
#include <chrono>
#include <bit>
#include <stdexcept>
#endif

namespace ipa {

namespace {
enum : uint64_t {
    kAttach = 0,  // (shim abi version) -> host abi version or 0
};
#if defined(_WIN32)
void write_frame(const std::filesystem::path& path, D3D12_RESOURCE_DESC desc, std::vector<uint8_t>& pixels) {
    if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM)
        for (size_t i = 0; i < pixels.size(); i += 4) std::swap(pixels[i], pixels[i+2]);
    BITMAPFILEHEADER file{};
    BITMAPINFOHEADER info{};
    file.bfType = 0x4d42;
    file.bfOffBits = sizeof file + sizeof info;
    file.bfSize = file.bfOffBits + DWORD(pixels.size());
    info.biSize = sizeof info;
    info.biWidth = LONG(desc.Width);
    info.biHeight = -LONG(desc.Height); // DXGI readback rows run top to bottom.
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biSizeImage = DWORD(pixels.size());
    Microsoft::WRL::Wrappers::FileHandle out(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                                         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!out.IsValid()) throw std::runtime_error("cannot create new capture BMP, Windows error " + std::to_string(GetLastError()));
    auto write = [&](const void* data, DWORD size) {
        DWORD wrote;
        if (!WriteFile(out.Get(), data, size, &wrote, nullptr) || wrote != size) {
            FILE_DISPOSITION_INFO incomplete{TRUE};
            SetFileInformationByHandle(out.Get(), FileDispositionInfo, &incomplete, sizeof incomplete);
            throw std::runtime_error("could not write swap-chain capture BMP");
        }
    };
    write(&file, sizeof file);
    write(&info, sizeof info);
    write(pixels.data(), info.biSizeImage);
}
bool capture_next(const Process& proc) {
    const uint64_t index = proc.presented_frames.load()+1;
    if (proc.opts.capture_frame.empty() || index < proc.opts.capture_frame_start) return false;
    const uint64_t offset = index - proc.opts.capture_frame_start;
    return offset % proc.opts.capture_frame_step == 0 && offset / proc.opts.capture_frame_step < proc.opts.capture_frame_count;
}
void record_frame(Process& proc, bool metal, std::chrono::steady_clock::time_point begin, double accepted,
                  const D3D12_RESOURCE_DESC& desc, std::vector<uint8_t>& pixels, double changed = -1) {
    const auto end = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count();
    const auto index = ++proc.presented_frames;
    if (index == 1) proc.first_present_us = elapsed;
    if (proc.frame_summary)
        proc.frame_summary->record(stderr, metal, static_cast<int64_t>(accepted*1.0e6), elapsed,
                                   proc.opts.runner_start_qpc_us);
    if (!proc.opts.frame_timings.empty()) {
        // DXGI acceptance is measured before CPU pixel readback. Keep every
        // frame available to the offscreen driver even on an external timeout.
        if (!proc.timing_stream) {
            proc.timing_stream.reset(_wfopen(proc.opts.frame_timings.c_str(),L"wbx"));
            if (!proc.timing_stream) throw std::runtime_error("cannot create new frame timings file");
            if (std::fputs("frame,source,dxgi_present_us,host_work_us,captured,compile_us,schedule_us,complete_us,resources_us,draw_calls,shared_buffers,upload_bytes,changed\n",proc.timing_stream.get()) < 0)
                throw std::runtime_error("cannot write frame timings header");
        }
        const auto costs = proc.metal ? proc.metal->timings : MetalGraphics::Timings{};
        if (std::fprintf(proc.timing_stream.get(),"%llu,%s,%lld,%lld,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.5f\n",
                static_cast<unsigned long long>(index),metal ? "CAMetalLayer" : "UIWindow",
                static_cast<long long>(accepted*1.0e6),static_cast<long long>(elapsed),!pixels.empty(),
                costs.compile_us,costs.schedule_us,costs.complete_us,costs.resources_us,costs.draw_calls,
                costs.shared_buffers,costs.upload_bytes,changed) < 0 ||
            std::fflush(proc.timing_stream.get()) != 0) throw std::runtime_error("cannot write frame timings");
        if (proc.metal) proc.metal->timings = {};
    }
    if (pixels.empty()) return;
    auto path = proc.opts.capture_frame;
    if (index > 1)
        path.replace_filename(path.stem().wstring() + L"-" + std::to_wstring(index) + L".bmp");
    write_frame(path, desc, pixels);
    proc.captured_frames.push_back({metal, std::chrono::duration_cast<std::chrono::microseconds>(
        end - proc.frame_epoch).count(), elapsed});
}

void metal_call(Cpu& c, uint64_t op) {
    if (!c.proc.shim_attached) throw std::runtime_error("Metal bridge without attached IPAShim");
    static const bool trace_locks = std::getenv("IPA_METAL_LOCK_TIMING") != nullptr;
    const auto waiting = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool composes = op == IPAMetalFilteredOverlayLayers || op == IPAMetalOverlayLayers || op == IPAMetalOverlayTexture ||
                          (op == IPAMetalPresent && !c.x(2));
    std::unique_lock order(c.proc.present_mutex, std::defer_lock);
    if (composes) order.lock();
    std::unique_lock lock(c.proc.metal_mutex);
    // The frame before this one still reads the pictures that are replaced here.
    if (composes && c.proc.metal && c.proc.window_layer) c.proc.metal->finish_frame(c.proc.window_layer, lock);
    const auto acquired = trace_locks ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!c.proc.metal) {
        c.proc.metal = std::make_unique<MetalGraphics>();
        c.proc.metal->open_pipeline_library(shader_cache_directory());
    }
    auto& gpu = *c.proc.metal;
    const bool profile = !c.proc.opts.frame_timings.empty() && op != IPAMetalPresent;
    gpu.measure_submissions = profile;
    const auto start = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t result = 0;
    switch (op) {
    case IPAMetalDeviceName: {
        const auto& name = gpu.adapter_name();
        if (c.x(1) < name.size()+1 || !c.proc.mem.write(c.x(0), name.c_str(), name.size()+1))
            throw std::invalid_argument("invalid MTLDevice name buffer");
        result = gpu.adapter_id();
        break;
    }
    case IPAMetalNewQueue: result = gpu.new_queue(); break;
    case IPAMetalFilteredOverlayLayers:
    case IPAMetalOverlayLayers:
    case IPAMetalOverlayTexture: {
        auto& proc = c.proc;
        if (!proc.window_overlay) proc.window_overlay = std::make_unique<WindowOverlay>();
        auto& composite = *proc.window_overlay;
        if (op != IPAMetalOverlayTexture) {
            if (!c.x(1) || c.x(1) > 128) throw std::invalid_argument("GPU overlay layer count");
            std::vector<IPAFilteredOverlayLayer> layers(size_t(c.x(1)));
            if (op == IPAMetalFilteredOverlayLayers) {
                if (!proc.mem.read(c.x(0),layers.data(),layers.size()*sizeof(layers[0])))
                    throw std::invalid_argument("GPU filtered overlay address");
            } else {
                std::vector<IPAMetalOverlayLayer> plain(layers.size());
                if (!proc.mem.read(c.x(0),plain.data(),plain.size()*sizeof(plain[0])))
                    throw std::invalid_argument("GPU overlay layers address");
                for (size_t i=0; i<plain.size(); ++i) layers[i].plane = plain[i];
            }
            composite.layers.resize(layers.size());
            composite.rgba.clear(); composite.texture.Reset();
            for (size_t i = 0; i < layers.size(); ++i) {
                const auto& effect = layers[i];
                const auto& data = effect.plane;
                auto& target = composite.layers[i];
                if (effect.backdrop && (data.texture || !std::isfinite(effect.sigma_x) || !std::isfinite(effect.sigma_y) ||
                    effect.sigma_x < 0 || effect.sigma_y < 0 || !std::isfinite(effect.saturation)))
                    throw std::invalid_argument("invalid backdrop filter parameters");
                target.backdrop = effect.backdrop != 0;
                target.sigma_x = effect.sigma_x; target.sigma_y = effect.sigma_y; target.saturation = effect.saturation;
                if (!std::isfinite(data.x) || !std::isfinite(data.y) || !std::isfinite(data.width) || !std::isfinite(data.height) ||
                    data.x < 0 || data.y < 0 || data.width <= 0 || data.height <= 0 ||
                    data.x + data.width > 1.0001f || data.y + data.height > 1.0001f)
                    throw std::invalid_argument("GPU overlay layer rectangle");
                target.x = data.x; target.y = data.y; target.span_x = data.width; target.span_y = data.height;
                if (data.texture) {
                    target.rgba.clear();
                    gpu.snapshot_overlay(data.texture,target,lock);
                } else {
                    if (data.bitmap.bytes) {
                        if (!data.bitmap.width || !data.bitmap.height || data.bitmap.width > 16384 || data.bitmap.height > 16384)
                            throw std::invalid_argument("GPU overlay layer bitmap size");
                        target.rgba.resize(size_t(data.bitmap.width)*data.bitmap.height*4);
                        if (!proc.mem.read(data.bitmap.bytes,target.rgba.data(),target.rgba.size()))
                            throw std::invalid_argument("GPU overlay layer bitmap address");
                        target.width = data.bitmap.width; target.height = data.bitmap.height;
                        target.bitmap_revision = ++composite.bitmap_revision;
                    } else if (target.texture || target.rgba.empty()) throw std::invalid_argument("GPU overlay bitmap cache miss");
                    target.texture.Reset();
                }
            }
            ++composite.revision;
        } else {
            composite.layers.clear();
            if (c.x(1)) {
                const auto data = proc.mem.load<IPAMetalOverlayBitmap>(c.x(1));
                if (!data || data->width > 16384 || data->height > 16384 ||
                    ((!data->bytes || !data->width || !data->height) && (data->bytes || data->width || data->height)))
                    throw std::invalid_argument("GPU overlay bitmap descriptor");
                auto& overlay = *proc.window_overlay;
                overlay.rgba.resize(size_t(data->width)*data->height*4);
                if (data->bytes && !proc.mem.read(data->bytes,overlay.rgba.data(),overlay.rgba.size()))
                    throw std::invalid_argument("GPU overlay bitmap address");
                overlay.width = data->width;
                overlay.height = data->height;
                ++overlay.bitmap_revision;
            }
            gpu.snapshot_overlay(c.x(0),*proc.window_overlay,lock);
        }
        if (proc.window_layer) {
            const auto begin = std::chrono::steady_clock::now();
            std::vector<uint8_t> pixels;
            double time;
            auto desc = gpu.present(proc.window_layer,0,proc.render_window.get(),
                                    capture_next(proc) ? &pixels : nullptr,time,lock,proc.window_overlay.get());
            record_frame(proc,false,begin,time,desc,pixels);
        }
        break;
    }
    case IPAMetalBufferLayout:
        if (!c.proc.mem.store(c.x(1), gpu.buffer_layout(c.x(0)))) throw std::invalid_argument("MTLSizeAndAlign result");
        break;
    case IPAMetalTextureLayout: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(0));
        if (!desc || !c.proc.mem.store(c.x(1), gpu.texture_layout(*desc))) throw std::invalid_argument("MTLTexture heap layout");
        break;
    }
    case IPAMetalNewHeap: result = gpu.new_heap(c.x(0)); break;
    case IPAMetalDiscard: gpu.discard(c.x(0), c.proc.mem); break;
    case IPAMetalNewPipeline: {
        auto info = c.proc.mem.load<IPAMetalPipelineInfo>(c.x(0));
        if (!info) throw std::invalid_argument("MTLRenderPipelineDescriptor bridge address");
        result = gpu.new_pipeline(*info);
        break;
    }
    case IPAMetalCompileLibrary: result = compile_metal_library(gpu, c.proc.mem, c.x(0), lock); break;
    case IPAMetalOpenLibrary: result = open_metal_library(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalOpenLibraryFile: result = open_metal_library_file(gpu, c.proc.files, int(c.x(0))); break;
    case IPAMetalStitchLibrary: result = stitch_metal_library(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalFindFunction: result = find_metal_function(gpu, c.proc.mem, c.x(0), c.x(1)); break;
    case IPAMetalFunctionName: result = metal_function_name(gpu, c.proc.mem, c.x(0), c.x(1), c.x(2)); break;
    case IPAMetalTranslateFunction: result = translate_metal_function(gpu, c.proc.mem, c.x(0), lock); break;
    case IPAMetalPrepareCompute: gpu.prepare_compute(c.x(0)); break;
    case IPAMetalComputeWidth: result = gpu.compute_width(); break;
    case IPAMetalMaxBufferLength: result = gpu.max_buffer_length(); break;
    case IPAMetalAdapterMemorySize:
        if (c.x(0) > 1) throw std::invalid_argument("MTLDevice memory capacity kind");
        result = c.x(0) ? gpu.dedicated_memory_size() : gpu.shared_memory_size();
        break;
    case IPAMetalNewSampler: {
        auto info = c.proc.mem.load<IPAMetalSamplerInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLSamplerDescriptor");
        result = gpu.new_sampler(*info);
        break;
    }
    case IPAMetalNewDepthStencil: {
        auto info = c.proc.mem.load<IPAMetalDepthInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLDepthStencilDescriptor");
        result = gpu.new_depth_stencil(*info);
        break;
    }
    case IPAMetalHeapMetric: result = gpu.heap_metric(c.x(0), c.x(1), c.x(2)); break;
    case IPAMetalHeapBuffer: result = gpu.new_buffer(c.x(1), c.x(2), 0, c.proc.mem, c.x(0)); break;
    case IPAMetalHeapTexture: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(1));
        if (!desc) throw std::invalid_argument("MTLHeap texture descriptor");
        result = gpu.create_texture(*desc, c.x(0));
        break;
    }
    case IPAMetalMakeAliasable: gpu.make_aliasable(c.x(0)); break;
    case IPAMetalNewBuffer:
        result = gpu.new_buffer(c.x(0), c.x(1), c.x(2), c.proc.mem);
        break;
    case IPAMetalNewMappedBuffer: {
        uint64_t contents = 0;
        result = gpu.new_mapped_buffer(c.x(0), contents, c.proc.mem);
        if (result && !c.proc.mem.store(c.x(1), contents)) throw std::invalid_argument("MTLBuffer contents result");
        break;
    }
    case IPAMetalComplete: {
        const auto times = gpu.complete(c.x(0) & ~IPAMetalTicketWritesShared, c.proc.mem, &lock);
        if (!c.proc.mem.store(c.x(1), times)) throw std::invalid_argument("MTLCommandBuffer GPU times result");
        break;
    }
    case IPAMetalSchedule:
    case IPAMetalSubmit:
    case IPAMetalSubmitTransfers: {
        auto stride = op == IPAMetalSubmit ? sizeof(IPAMetalCommandV1) : sizeof(IPAMetalCommand);
        if (c.x(2) > SIZE_MAX / sizeof(IPAMetalCommand)) throw std::length_error("Metal command count");
        size_t bytes = size_t(c.x(2)) * stride;
        if (bytes && !c.proc.mem.check(c.x(1), bytes, kProtRead)) throw std::invalid_argument("invalid Metal command list");
        std::vector<IPAMetalCommand> commands(size_t(c.x(2)));
        if (op == IPAMetalSubmit) {
            for (size_t i=0; i<commands.size(); ++i)
                if (!c.proc.mem.read(c.x(1)+i*stride, &commands[i], stride)) throw std::invalid_argument("unreadable Metal command");
        } else if (bytes && !c.proc.mem.read(c.x(1), commands.data(), bytes)) throw std::invalid_argument("unreadable Metal commands");
        if (profile)
            for (const auto& cmd : commands)
                if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) ++gpu.timings.draw_calls;
        if (op == IPAMetalSchedule) result = gpu.schedule(c.x(0), commands, c.proc.mem);
        else gpu.submit(c.x(0), commands, c.proc.mem);
        break;
    }
    case IPAMetalNewTexture: {
        auto info = c.proc.mem.load<IPAMetalTextureInfo>(c.x(0));
        if (!info) throw std::invalid_argument("invalid MTLTextureDescriptor");
        result = gpu.new_texture(*info);
        break;
    }
    case IPAMetalRelease:
        gpu.release(c.x(0));
        if (c.proc.window_layer == c.x(0)) c.proc.window_layer = 0;
        break;
    case IPAMetalCreateTexture: {
        auto desc = c.proc.mem.load<IPAMetalTextureDescriptor>(c.x(0));
        if (!desc) throw std::invalid_argument("invalid MTLTextureDescriptor");
        result = gpu.create_texture(*desc);
        break;
    }
    case IPAMetalAttachSurface:
        gpu.attach_surface(c.x(0), c.x(1), c.x(2), c.proc.mem);
        break;
    case IPAMetalNewTextureView: {
        auto view = c.proc.mem.load<IPAMetalTextureView>(c.x(1));
        if (!view) throw std::invalid_argument("invalid MTLTexture view");
        result = gpu.new_texture_view(c.x(0), *view);
        break;
    }
    case IPAMetalWriteRegion:
    case IPAMetalReadRegionBytes: {
        auto region = c.proc.mem.load<IPAMetalTransfer>(c.x(1));
        if (!region) throw std::invalid_argument("invalid MTLTexture transfer region");
        gpu.transfer(c.x(0), *region, c.proc.mem, op == IPAMetalWriteRegion);
        break;
    }
    case IPAMetalNewLayer: result = gpu.new_layer(); break;
    case IPAMetalPresent: {
        auto& proc = c.proc;
        // Upper drawables belong to the window compositor. Accept completed
        // GPU drawing without an extra, undisplayed DXGI swap chain and copy.
        if (c.x(2)) {
            if (proc.window_layer == c.x(0)) {
                gpu.detach_surface(proc.window_layer);
                proc.window_layer = 0;
            }
            const double time = gpu.accept_overlay(c.x(1),lock);
            result = std::bit_cast<uint64_t>(time);
            break;
        }
        proc.software_surface.reset();
        if (proc.opts.show_window) {
            if (!proc.render_window) {
                proc.render_window = std::make_unique<RenderWindow>(proc);
            }
        }
        if (proc.window_layer != c.x(0)) {
            if (proc.window_layer) gpu.detach_surface(proc.window_layer);
            gpu.detach_surface(c.x(0)); // this layer may have presented offscreen
        }
        proc.window_layer = c.x(0);
        const bool capture = capture_next(proc);
        std::vector<uint8_t> pixels;
        const auto begin = std::chrono::steady_clock::now();
        double presented_time;
        double changed = -1;
        auto desc = gpu.present(c.x(0), c.x(1), proc.render_window.get(),
                                capture ? &pixels : nullptr, presented_time, lock, proc.window_overlay.get(),
                                proc.opts.frame_changes ? &changed : nullptr);
        result = std::bit_cast<uint64_t>(presented_time);
        record_frame(proc, true, begin, presented_time, desc, pixels, changed);
        break;
    }
    case IPAMetalCommit: {
        if (c.x(2) > SIZE_MAX / sizeof(IPAMetalClear)) throw std::length_error("MTLCommandBuffer command count");
        const size_t bytes = size_t(c.x(2)) * sizeof(IPAMetalClear);
        if (bytes && !c.proc.mem.check(c.x(1), bytes, kProtRead)) throw std::invalid_argument("invalid MTLCommandBuffer commands");
        std::vector<IPAMetalClear> commands(size_t(c.x(2)));
        if (bytes && !c.proc.mem.read(c.x(1), commands.data(), bytes)) throw std::invalid_argument("unreadable MTLCommandBuffer commands");
        gpu.commit(c.x(0), commands);
        break;
    }
    case IPAMetalReadPixels: {
        auto region = c.proc.mem.load<IPAMetalReadRegion>(c.x(1));
        if (!region) throw std::invalid_argument("invalid getBytes region pointer");
        auto pixels = gpu.read(c.x(0), *region);
        const auto row = size_t(region->width)*4;
        if (region->destination > UINT64_MAX-row || (region->height-1) > (UINT64_MAX-region->destination-row)/region->row_bytes)
            throw std::invalid_argument("getBytes destination overflow");
        for (uint32_t y = 0; y < region->height; ++y)
            if (!c.proc.mem.write(region->destination + y*region->row_bytes, pixels.data()+y*row, row))
                throw std::invalid_argument("invalid getBytes destination");
        break;
    }
    }
    if (trace_locks) {
        const auto done = std::chrono::steady_clock::now();
        const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(acquired-waiting).count();
        const auto held = std::chrono::duration_cast<std::chrono::microseconds>(done-acquired).count();
        if (waited >= 1000 || held >= 1000)
            std::fprintf(stderr,"[metal-lock] op=%llu wait_us=%lld elapsed_us=%lld\n",(unsigned long long)op,(long long)waited,(long long)held);
    }
    if (profile) {
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count();
        if (op == IPAMetalCompileLibrary || op == IPAMetalTranslateFunction) gpu.timings.compile_us += us;
        else if (op == IPAMetalComplete) gpu.timings.complete_us += us;
        else if (op == IPAMetalSchedule || op == IPAMetalSubmit || op == IPAMetalSubmitTransfers) gpu.timings.schedule_us += us;
        else gpu.timings.resources_us += us;
    }
    c.set_x(0, result);
}

void present_software(Cpu& c) {
    auto& proc = c.proc;
    const uint64_t width = c.x(1), height = c.x(2);
    if (!proc.shim_attached || !width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("invalid software frame dimensions");
    std::lock_guard order(proc.present_mutex);
    std::lock_guard lock(proc.metal_mutex);
    if (proc.window_layer) {
        proc.metal->detach_surface(proc.window_layer);
        proc.window_layer = 0;
    }
    proc.window_overlay.reset();
    const auto start = std::chrono::steady_clock::now();
    auto& upload = proc.software_upload;
    upload.resize(width * height * 4);
    if (!proc.mem.read(c.x(0), upload.data(), upload.size()))
        throw std::invalid_argument("unreadable Core Graphics bitmap");
    if (proc.opts.show_window && !proc.render_window) proc.render_window = std::make_unique<RenderWindow>(proc);
    if (!proc.software_surface || width != proc.surface_width || height != proc.surface_height) {
        proc.software_surface.reset();
        proc.software_surface = std::make_unique<D3D12Surface>(proc.render_window ? proc.render_window->fit_drawable(UINT(width), UINT(height)) : nullptr,
                                                              UINT(width), UINT(height));
        proc.surface_width = UINT(width);
        proc.surface_height = UINT(height);
    }
    const bool capture = capture_next(proc);
    std::vector<uint8_t> pixels;
    proc.software_surface->upload_rgba(upload, width * 4);
    proc.software_surface->present(capture ? &pixels : nullptr);
    D3D12_RESOURCE_DESC desc{};
    desc.Width = width;
    desc.Height = UINT(height);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    record_frame(proc, false, start, proc.software_surface->presented_time(), desc, pixels);
    c.set_x(0, 0);
}

void update_window_overlay(Cpu& c) {
    auto& proc = c.proc;
    const uint64_t address = c.x(0), width = c.x(1), height = c.x(2);
    if (!proc.shim_attached || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || ((!width || !height || !address) && (width || height || address)))
        throw std::invalid_argument("invalid UIKit overlay bitmap");
    std::lock_guard order(proc.present_mutex);
    std::unique_lock lock(proc.metal_mutex);
    if (proc.metal && proc.window_layer) proc.metal->finish_frame(proc.window_layer, lock);
    if (!proc.window_overlay) proc.window_overlay = std::make_unique<WindowOverlay>();
    auto& overlay = *proc.window_overlay;
    const bool empty = overlay.rgba.empty() && !overlay.texture && overlay.layers.empty();
    if (!address && empty) { c.set_x(0,0); return; }
    overlay.texture.Reset();
    overlay.layers.clear();
    overlay.rgba.resize(size_t(width)*height*4);
    if (address && !proc.mem.read(address,overlay.rgba.data(),overlay.rgba.size()))
        throw std::invalid_argument("unreadable UIKit overlay bitmap");
    // Windows without content, such as that of a closed keyboard, cost nothing per frame.
    if (std::all_of(overlay.rgba.begin(), overlay.rgba.end(), [](uint8_t v) { return !v; })) overlay.rgba.clear();
    if (empty && overlay.rgba.empty()) { c.set_x(0,0); return; }
    overlay.width = UINT(width);
    overlay.height = UINT(height);
    ++overlay.revision;
    ++overlay.bitmap_revision;
    if (proc.window_layer) {
        const auto start = std::chrono::steady_clock::now();
        std::vector<uint8_t> pixels;
        double time;
        auto desc = proc.metal->present(proc.window_layer,0,proc.render_window.get(),
                                        capture_next(proc) ? &pixels : nullptr,time,lock,&overlay);
        record_frame(proc,false,start,time,desc,pixels);
    }
    c.set_x(0,0);
}
#endif
}  // namespace

void bridge_call(Cpu& c) {
    const uint64_t op = c.x(16);
#if defined(_WIN32)
    if (op >= IPAAudioOpen && op <= IPAAudioRate) {
        try {
            if (!c.proc.shim_attached) throw std::runtime_error("shim not attached");
            switch (op) {
            case IPAAudioOpen: c.set_x(0, c.proc.audio.open(c.x(0), c.x(1), c.x(2), c.proc.opts.mute_audio)); break;
            case IPAAudioWrite:
                c.set_x(0, c.proc.audio.write(c.x(0), c.proc.mem, c.x(1), c.x(2), c.proc.exiting));
                break;
            case IPAAudioClose: c.set_x(0, c.proc.audio.close(c.x(0))); break;
            case IPAAudioRate: c.set_x(0, AudioOutput::default_rate()); break;
            }
        } catch (const std::exception& e) { c.fault(std::string("audio output: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op == IPAKeychainLoad || op == IPAKeychainCommit) {
        try { keychain_call(c, op); }
        catch (const std::exception& e) { c.fault(std::string("keychain: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op == IPATrustVerify) {
        try { certificate_trust_call(c); }
        catch (const std::exception& e) { c.fault(std::string("certificate trust: ") + e.what(), c.pc()-4, 0); }
        return;
    }
    if (op >= IPAMetalDeviceName && op <= IPAMetalLastOp) {
        try { metal_call(c, op); }
        catch (const std::exception& e) { c.fault(std::string("Metal bridge: ") + e.what(), c.pc()-4, 0); }
        return;
    }
#endif
    switch (op) {
    case kAttach: {
        const uint64_t guest = c.x(0);
        const bool ok = guest == kBridgeAbiVersion;
        c.proc.shim_attached = ok;
        std::fprintf(stderr, "[bridge] shim attached: guest abi %llu, host abi %llu%s\n", (unsigned long long)guest,
                     (unsigned long long)kBridgeAbiVersion, ok ? "" : " (incompatible)");
        c.set_x(0, ok ? kBridgeAbiVersion : 0);
        return;
    }
    case 1: {
        const auto panel = c.proc.opts.panel_display();
        if (!c.proc.shim_attached || !c.proc.opts.display.width_points ||
            c.x(1) != sizeof(IPADisplayConfig) ||
            !c.proc.mem.write(c.x(0), &panel, sizeof(panel))) {
            c.fault("invalid IPAShim display configuration request", c.pc() - 4, 0);
            return;
        }
        c.set_x(0, 0);
        return;
    }
    case IPAServiceDeclare: {
        const auto name = c.proc.mem.cstring(c.x(0), 256);
        if (!c.proc.shim_attached || !name) { c.fault("invalid IPAShim service declaration", c.pc() - 4, 0); return; }
        if (c.proc.opts.network) c.proc.kernel.declare_shim_service(*name);
        c.set_x(0, c.proc.opts.network);
        return;
    }
    case 2: {
        auto name = c.proc.mem.cstring(c.x(0), 256);
        c.fault("IPAShim unsupported: " + name.value_or("<unreadable interface name>"), c.pc() - 4, 0);
        return;
    }
#if defined(_WIN32)
    case IPAPointerEnabled:
        c.set_x(0, c.proc.opts.show_window && c.proc.shim_attached);
        return;
    case IPAPointerSubscribe:
        c.set_x(0, c.proc.opts.show_window && c.proc.shim_attached && c.proc.kernel.subscribe_pointer(uint32_t(c.x(0))));
        return;
    case IPAPointerNext: {
        IPAPointerEvent event{};
        if (!c.proc.shim_attached || c.x(1) != sizeof(event) || !c.proc.mem.check(c.x(0), sizeof(event), kProtWrite)) {
            c.fault("invalid pointer event destination", c.pc()-4, 0);
            return;
        }
        const bool available = c.proc.kernel.next_pointer(event);
        if (available) c.proc.mem.write(c.x(0), &event, sizeof(event));
        c.set_x(0, available);
        return;
    }
    case 5:
        c.set_x(0, c.proc.opts.show_window || !c.proc.opts.capture_frame.empty() || !c.proc.opts.frame_timings.empty());
        return;
    case 6:
        try { present_software(c); }
        catch (const std::exception& e) { c.fault(std::string("UIKit compositor: ") + e.what(), c.pc()-4, 0); }
        return;
    case 10:
        try { update_window_overlay(c); }
        catch (const std::exception& e) { c.fault(std::string("UIKit overlay: ") + e.what(),c.pc()-4,0); }
        return;
    case 4: {
        auto time = c.proc.cpu_clock.microseconds();
        if (!time) c.fault("clock: guest task CPU time unavailable", c.pc()-4, 0);
        else c.set_x(0, *time);
        return;
    }
    case 3: {
        if (!c.proc.shim_attached || c.x(1) != 16 || !c.proc.mem.check(c.x(0), 16, kProtWrite)) {
            c.fault("invalid IPAShim vendor identifier request", c.pc()-4, 0);
            return;
        }
        try {
            const auto id = vendor_identifier(c.proc.opts.device_state, c.proc.bundle_identifier);
            if (!c.proc.mem.write(c.x(0), id.data(), id.size())) throw std::runtime_error("output buffer unavailable");
            c.set_x(0, 0);
        } catch (const std::exception& e) {
            c.fault(std::string("virtual vendor identifier: ") + e.what(), c.pc()-4, 0);
        }
        return;
    }
    case 11: {
        const auto& id = c.proc.opts.device_udid;
        if (!c.proc.shim_attached || id.empty() || c.x(1) < id.size() + 1 ||
            !c.proc.mem.write(c.x(0), id.c_str(), id.size() + 1)) {
            c.fault("invalid virtual device UDID request", c.pc()-4, 0); return;
        }
        c.set_x(0, id.size()); return;
    }
#endif
    default:
        c.fault("unknown IPAShim bridge operation " + std::to_string(op), c.pc() - 4, 0);
        return;
    }
}

}  // namespace ipa
