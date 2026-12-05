#include "iosurface.h"
#include "cpu.h"
#include "guest_process.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <span>
#ifdef _WIN32
#include <windows.h>
#include <emmintrin.h>
#endif

namespace ipa {
namespace {
constexpr uint32_t bad_argument = 0xe00002c2, no_memory = 0xe00002bd;
struct SurfaceMappingRollback {
    GuestMemory& memory;
    SurfaceMemory& mapping;
    bool committed = false;
    ~SurfaceMappingRollback() { if (!committed) unmap_surface_memory(memory, mapping); }
};
template<typename T> T read_value(std::span<const uint8_t> bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}
struct Property { uint32_t type = 0; uint64_t number = 0; std::string text; };
using Properties = std::map<std::string, Property>;

// 21D61 IOSurfaceClientSetValue serializes an OSArray [value, key].
// See xnu libkern/OSSerializeBinary.h and OSSerializeBinary.cpp: each new
// object occupies one table slot (even a collection, before its children).
// A reference occupies none. The end bit belongs to the last *immediate*
// child, which can itself introduce another collection.
struct AttachmentReader {
    std::span<const uint8_t> bytes;
    std::string& missing;
    size_t at = 8;
    std::vector<size_t> objects{4}; // outer array at index zero
    std::vector<size_t> references;
    std::vector<size_t> open_collections{4};

    bool object(bool last, unsigned depth, size_t& resolved) {
        if (depth >= 64 || bytes.size()-at < 4) return false;
        const size_t start = at;
        const auto tag = read_value<uint32_t>(bytes,at);
        at += 4;
        if (bool(tag >> 31) != last) return false;
        const auto kind = (tag >> 24) & 0x7f, count = tag & 0xffffff;
        if (kind == 12) {
            if (count >= objects.size()) return false;
            resolved = objects[count];
            if (std::find(open_collections.begin(),open_collections.end(),resolved) != open_collections.end()) return false;
            references.push_back(start-8);
            return true;
        }
        resolved = start;
        objects.push_back(start);
        if (kind >= 1 && kind <= 3) {
            const size_t children = kind == 1 ? 2*count : count;
            if (children > (bytes.size()-at)/4) return false;
            open_collections.push_back(start);
            for (size_t i = 0; i < children; ++i) {
                size_t child;
                if (!object(i+1 == children,depth+1,child)) return false;
                if (kind == 1 && !(i & 1) && !is_string(child)) return false;
            }
            open_collections.pop_back();
            return true;
        }
        size_t length = 0;
        switch (kind) {
        case 4:
            if (count != 8 && count != 16 && count != 31 && count != 32 && count != 63 && count != 64)
                return false;
            length = 8;
            break;
        case 8: case 9: case 10:
            length = (count+3) & ~3u;
            break;
        case 11: break;
        default:
            missing = "IOSurface attachment value type " + std::to_string(kind);
            return false;
        }
        if (length > bytes.size()-at || (kind == 8 && (!count || bytes[at+count-1]))) return false;
        at += length;
        return true;
    }

    bool is_string(size_t offset) const {
        const auto kind = (read_value<uint32_t>(bytes,offset) >> 24) & 0x7f;
        return kind == 8 || kind == 9;
    }
};

// xnu-10002.81.5 libkern/c++/OSSerializeBinary.cpp. The root dictionary is
// object zero; reference records reuse an earlier object without adding one.
bool read_properties(std::span<const uint8_t> bytes, Properties& properties, std::string& missing) {
    if (bytes.size() < 8 || read_value<uint32_t>(bytes, 0) != 0xd3) return false;
    const auto root = read_value<uint32_t>(bytes, 4);
    if ((root >> 24) != 0x81) return false;
    const size_t pairs = root & 0xffffff;
    if (pairs > (bytes.size()-8)/8) return false;
    size_t at = 8;
    std::vector<Property> objects(1);
    std::string key;
    for (size_t i = 0; i < pairs * 2; ++i) {
        if (bytes.size()-at < 4) return false;
        const auto tag = read_value<uint32_t>(bytes, at);
        at += 4;
        if (bool(tag >> 31) != (i+1 == pairs*2)) return false;
        const auto type = (tag >> 24) & 0x7f, length = tag & 0xffffff;
        Property value;
        value.type = type;
        if (type == 12) {
            if (!length || length >= objects.size()) return false;
            value = objects[length];
        } else {
            if (type == 4) {
                if (bytes.size()-at < 8 || length > 64) return false;
                value.number = read_value<uint64_t>(bytes, at);
                at += 8;
            } else if (type == 8 || type == 9) {
                const auto padded = (length+3) & ~3u;
                if (padded > bytes.size()-at || (type == 8 && (!length || bytes[at+length-1]))) return false;
                value.text.assign(reinterpret_cast<const char*>(bytes.data()+at), length-unsigned(type == 8));
                at += padded;
            } else if (type == 11) value.number = length != 0;
            else {
                missing = "IOSurface property " + key + " with serialized type " + std::to_string(type);
                return false;
            }
            objects.push_back(value);
        }
        if (!(i & 1)) {
            if (value.type != 8 && value.type != 9) return false;
            key = value.text;
        } else properties[key] = std::move(value);
    }
    return at == bytes.size();
}
}

uint32_t create_surface(Cpu& cpu, Port& port, IpcDomain& domain, const std::vector<uint8_t>& req,
                        std::array<uint8_t, surface_reply_size>& out, std::string& missing) {
    // 21D61 IOSurfaceRootUserClient dispatch table 0xfffffff027d0c328,
    // selector 0: one scalar, variable property dictionary, 0xa68 output.
    if (req.size() < 92 || read_value<uint32_t>(req, 36) != 1) return bad_argument;
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface creation across tasks"; return 0; }
    const uint64_t parent = read_value<uint64_t>(req, 40);
    if (parent > UINT32_MAX) return bad_argument;
    if (parent) {
        if (!port.surfaces.contains(uint32_t(parent))) return bad_argument;
        missing = "IOSurface child allocation"; return 0;
    }
    const auto in_bytes = read_value<uint32_t>(req, 48);
    const size_t tail = 52 + ((size_t(in_bytes)+3) & ~size_t(3));
    if (tail + 40 != req.size()) return bad_argument;
    if (read_value<uint64_t>(req, tail) || read_value<uint64_t>(req, tail+8)) {
        missing = "out-of-line IOSurface creation properties"; return 0;
    }
    if (read_value<uint32_t>(req, tail+16) != out.size() || read_value<uint32_t>(req, tail+20) ||
        read_value<uint64_t>(req, tail+24) || read_value<uint64_t>(req, tail+32)) return bad_argument;
    Properties props;
    if (!read_properties(std::span(req).subspan(52, in_bytes), props, missing)) return bad_argument;
    const std::string_view numeric[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement",
        "IOSurfaceElementWidth", "IOSurfaceElementHeight", "IOSurfaceBytesPerRow", "IOSurfaceOffset",
        "IOSurfaceAllocSize", "IOSurfacePixelFormat"};
    bool allow_casting = true;
    bool preallocate_pages = false;
    uint32_t device_map_cache_attribute = 0, cache_mode = 0;
    std::string name;
    for (const auto& [key, val] : props) {
        if (std::find(std::begin(numeric), std::end(numeric), key) != std::end(numeric)) {
            if (val.type != 4 || val.number > UINT32_MAX) return bad_argument;
        } else if (key == "IOSurfaceName") {
            // IOSurfaceRef.h: optional debugging label supplied by the creator.
            if (val.type != 8 && val.type != 9) return bad_argument;
            name = val.text;
        } else if (key == "IOSurfacePixelSizeCastingAllowed") {
            if (val.type != 11) return bad_argument;
            allow_casting = val.number != 0;
        } else if (key == "IOSurfaceAllocateFromSuperbuffer") {
            // 21D61 IOSurface 0xfffffff029cf4988..4a04 reads an OSNumber
            // pool preference. 0xfffffff029cf50c0..5178 falls through to
            // ordinary allocation when the pool or its allocation is absent.
            // This host has no superbuffer pool; use that same fallback.
            if (val.type != 4) return bad_argument;
        } else if (key == "IOSurfaceProtectionOptions") {
            // 21D61 IOSurface 0xfffffff029cf2e24..2eb4: OSNumber,
            // range 0..15. Zero selects ordinary unprotected storage.
            if (val.type != 4 || val.number > 15) return bad_argument;
            if (val.number) {
                missing = "IOSurface protected allocation " + std::to_string(val.number);
                return 0;
            }
        } else if (key == "IOSurfacePreallocPages") {
            // 21D61 driver 0xfffffff029cef3b0..3f8 reads the OSBoolean
            // and passes the flag to the backing allocator at 0xfffffff029cf5108.
            preallocate_pages = val.type == 11 && val.number;
        } else if (key == "IOSurfaceMapCacheAttribute") {
            // 21D61 IOSurface 0xfffffff029cf4358..43a0 dynamically casts
            // this separate key to OSNumber and takes its unsigned32BitValue.
            // The getter at 0xfffffff029cf9140 is used by AppleAVE2,
            // AppleJPEGDriver and AppleM2ScalerCSCDriver for their IOMD
            // mapping caches. The CPU view uses IOSurfaceCacheMode.
            if (val.type == 4) device_map_cache_attribute = uint32_t(val.number);
        } else if (key == "IOSurfaceCacheMode") {
            // 21D61 IOSurface 0xfffffff029cf42dc..4334 masks the
            // OSNumber with kIOMapCacheMask (IOKit/IOMapTypes.h).
            // Default/copyback use ordinary RAM; write-combine uses an
            // actual SEC_WRITECOMBINE section with separate cached state.
            if (val.type != 4) return bad_argument;
            const auto mode = val.number & 0xf00;
            if (mode >= 0xa00) return bad_argument;
            if (mode != 0 && mode != 0x300 && mode != 0x400) {
                missing = "IOSurface cache mode " + std::to_string(mode);
                return 0;
            }
            cache_mode = uint32_t(mode);
        } else { missing = "IOSurface creation property " + key; return 0; }
    }
    auto number = [&](const char* key, uint64_t fallback = 0) {
        const auto it = props.find(key);
        return it == props.end() ? fallback : it->second.number;
    };
    const uint64_t w = number("IOSurfaceWidth"), h = number("IOSurfaceHeight");
    const uint64_t bpe = number("IOSurfaceBytesPerElement", 1);
    const uint64_t ew = number("IOSurfaceElementWidth", 1), eh = number("IOSurfaceElementHeight", 1);
    if (w > 16384 || h > 16384 || ew == 0 || ew > UINT8_MAX || eh == 0 || eh > UINT8_MAX ||
        bpe == 0 || bpe > UINT16_MAX) return bad_argument;
    const auto min_row = ((w+ew-1)/ew)*bpe;
    const auto pitch = number("IOSurfaceBytesPerRow", (min_row+255)&~uint64_t(255));
    const auto offset = number("IOSurfaceOffset"), min_size = offset + pitch*((h+eh-1)/eh);
    const auto size = number("IOSurfaceAllocSize", min_size);
    if (pitch < min_row || pitch > INT32_MAX || !size || size > UINT32_MAX || size < min_size) return bad_argument;
    if (!domain.next_surface_id) return no_memory;
#ifdef _WIN32
    const auto data_size = GuestMemory::page_ceil(size);
    SurfaceMemory memory;
    if (!map_surface_memory(cpu.proc.mem, data_size, cache_mode == 0x400, memory)) return no_memory;
    SurfaceMappingRollback rollback{cpu.proc.mem, memory};
    try {
    if (preallocate_pages) {
        // A committed pagefile section is demand-zero until first access.
        // Fault in each host page before returning this new surface.
        SYSTEM_INFO system_info{};
        GetSystemInfo(&system_info);
        volatile uint8_t* storage = cpu.proc.mem.ptr(memory.address);
        for (uint64_t at = 0; at < data_size; at += system_info.dwPageSize) storage[at] = 0;
        // Publish host WC stores before returning pointers and cached state.
        if (cache_mode == 0x400) _mm_sfence();
    }
    const auto id = domain.next_surface_id;
    const auto state = memory.state;
    // IOSurfaceClientAllowsPixelSizeCasting (21D61, 0x1a9c000c8) reads
    // byte 0x2c from the shared state. IOSurfaceRef.h defaults it to true.
    if (!cpu.proc.mem.store<uint8_t>(state+0x2c, allow_casting)) {
        return no_memory;
    }
    auto object = std::make_shared<SurfaceObject>();
    object->id = id;
    object->storage = memory.storage;
    object->name = std::move(name);
    object->device_map_cache_attribute = device_map_cache_attribute;
    if (cpu.proc.opts.trace_kernel && device_map_cache_attribute)
        std::fprintf(stderr, "[iosurface] id=%u device map cache attribute=%u\n", id, object->device_map_cache_attribute);
    // Driver 0xfffffff029d0137c..14f0 zeroes the output, then reports
    // the mapping, ID and single-image geometry. 21D61 IOSurfaceClient
    // 0x1a9bf9cf0 copies these fields into its own object at +0x68.
    auto put = [&](size_t pos, auto value) { std::memcpy(out.data()+pos, &value, sizeof value); };
    // Client-specific state is separate from the per-surface state;
    // IOSurfaceClientGetDetachModeCode reads +0x28 via the third pointer.
    put(0, memory.address); put(8, state); put(0x10, memory.client_state); put(0x18, id); put(0x1c, uint32_t(size));
    put(0x20, uint32_t(w)); put(0x24, uint32_t(h)); put(0x28, uint32_t(pitch));
    put(0x2c, uint32_t(offset)); put(0x30, uint32_t(number("IOSurfacePixelFormat")));
    put(0x34, uint32_t(size)); put(0x40, uint16_t(bpe)); put(0x42, uint8_t(ew)); put(0x43, uint8_t(eh));
    // 21D61 driver 0xfffffff029d01480..1490 exports the masked CPU cache
    // mode at +0x44; IOSurfaceGetCacheMode reads it through client+0xac.
    put(0x44, cache_mode);
    object->description = out;
    std::erase_if(domain.surface_objects, [](const auto& value) { return value.expired(); });
    domain.surface_objects.emplace_back(object);
    port.surfaces.emplace(id, Port::Surface{memory, object});
    ++domain.next_surface_id;
    rollback.committed = true;
    return 0;
    } catch (const std::bad_alloc&) { return no_memory; }
#else
    missing = "host IOSurface shared sections"; return 0;
#endif
}

uint32_t change_surface_value(Cpu& cpu, Port& port, const std::vector<uint8_t>& req,
                           uint32_t& generation, std::string& missing) {
    // IOSurfaceClientSetValue 0x1a9bfadb0 and 21D61 kext
    // 0xfffffff029d0e680: input ID + padding, serialized [value, key].
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface attachments across tasks"; return 0; }
    if (req.size() < 84 || read_value<uint32_t>(req,36)) return bad_argument;
    const size_t len = read_value<uint32_t>(req,40);
    const size_t tail = 44 + ((len+3) & ~size_t(3));
    if (tail+40 != req.size()) return bad_argument;
    if (len > 4096 || read_value<uint32_t>(req,tail+16) != 4 || read_value<uint32_t>(req,tail+20) ||
        read_value<uint64_t>(req,tail+24) || read_value<uint64_t>(req,tail+32)) return bad_argument;
    // device.defs and IOUserClient.cpp::is_io_connect_method switch from the
    // 4096-byte inband array to an input memory descriptor for larger data.
    const uint64_t address = read_value<uint64_t>(req,tail), length = read_value<uint64_t>(req,tail+8);
    std::span<const uint8_t> input = std::span(req).subspan(44,len);
    std::vector<uint8_t> external;
    if (address || length) {
        if (!address || len || length <= 4096 || length > UINT32_MAX ||
            !cpu.proc.mem.check(address,length,kProtRead)) return bad_argument;
        external.resize(size_t(length));
        if (!cpu.proc.mem.read(address,external.data(),external.size())) return bad_argument;
        input = external;
    }
    if (input.size() < 9) return bad_argument;
    const auto it = port.surfaces.find(read_value<uint32_t>(input,0));
    if (it == port.surfaces.end() || it->second.released) return bad_argument;
    auto& surface = it->second;
    const auto blob = input.subspan(8);
    if (read_value<uint32_t>(req,32) == 11) {
        // 21D61 IOSurfaceRootUserClient 0xfffffff029d0eac4: empty C string
        // clears the dictionary. A keyed removal requires a final NUL. The
        // driver increments the generation even when the key is absent and
        // preserves CreationProperties on a keyed removal (0xfffffff029cfb280).
        auto old = surface.object->attachments.end();
        uint32_t size = surface.object->attachments_size;
        if (!blob.front()) {
            size = 8;
        } else {
            if (blob.back()) return bad_argument;
            const std::string key(reinterpret_cast<const char*>(blob.data()));
            if (key != "CreationProperties") old = surface.object->attachments.find(key);
            if (old != surface.object->attachments.end())
                size -= uint32_t(4 + ((key.size()+4) & ~size_t(3)) + old->second.bytes.size());
        }
        generation = (surface.object->attachment_generation | 1u) + 2;
        if (!cpu.proc.mem.store(surface.state+0x28, size == 8 ? 0u : size) ||
            !cpu.proc.mem.store(surface.state+0x20, generation)) {
            missing = "IOSurface attachment status mapping"; return 0;
        }
        if (!blob.front()) surface.object->attachments.clear();
        else if (old != surface.object->attachments.end()) surface.object->attachments.erase(old);
        surface.object->attachment_generation = generation;
        surface.object->attachments_size = size;
        return 0;
    }
    if (input.size() < 20) return bad_argument;
    if (read_value<uint32_t>(blob,0) != 0xd3 || read_value<uint32_t>(blob,4) != 0x82000002) return bad_argument;
    AttachmentReader reader{blob,missing};
    size_t value_at, key_at;
    if (!reader.object(false,1,value_at) || value_at != 8) return bad_argument;
    const size_t value_end = reader.at;
    SurfaceObject::Attachment attachment{{}, std::move(reader.references), reader.objects.size()-1};
    if (!reader.object(true,1,key_at) || reader.at != blob.size() || !reader.is_string(key_at))
        return bad_argument;
    const auto tag = read_value<uint32_t>(blob,key_at);
    const size_t key_size = (tag & 0xffffff) - unsigned(((tag >> 24) & 0x7f) == 8);
    std::string key(reinterpret_cast<const char*>(blob.data()+key_at+4), key_size);
    attachment.bytes.assign(blob.begin()+value_at, blob.begin()+value_end);
    const auto old = surface.object->attachments.find(key);
    const size_t encoded_size = surface.object->attachments_size + attachment.bytes.size() +
        (old == surface.object->attachments.end() ? 4 + ((key.size()+1+3) & ~size_t(3)) : 0) -
        (old == surface.object->attachments.end() ? 0 : old->second.bytes.size());
    if (key_size >= 0xffffff || encoded_size > UINT32_MAX-8 ||
        (old == surface.object->attachments.end() && surface.object->attachments.size() == 0xffffff)) return no_memory;
    // 0xfffffff029cfad5c..ad68 updates the shared property's generation
    // for every set. Retain the serialized value itself, including its type.
    generation = (surface.object->attachment_generation | 1u) + 2;
    // IOSurfaceClientCopyValue 0x1a9bfa0ac skips fetching when the size
    // hint at +0x28 is zero, and compares the generation at +0x20.
    if (!cpu.proc.mem.store<uint32_t>(surface.state+0x28,uint32_t(encoded_size)) ||
        !cpu.proc.mem.store(surface.state+0x20, generation)) { missing = "IOSurface attachment status mapping"; return 0; }
    surface.object->attachments.insert_or_assign(std::move(key),std::move(attachment));
    surface.object->attachments_size = uint32_t(encoded_size);
    surface.object->attachment_generation = generation;
    return 0;
}

uint32_t copy_surface_values(Cpu& cpu, Port& port, const std::vector<uint8_t>& req,
                             std::vector<uint8_t>& inband, uint64_t& out_size, std::string& missing) {
    // Client at 0x1a9bfa198 passes an ID, padding and an empty key. Driver
    // 0xfffffff029d0e81c returns generation at +4 and OSSerialize at +8.
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface attachments across tasks"; return 0; }
    if (req.size() < 84 || read_value<uint32_t>(req,36)) return bad_argument;
    const size_t len = read_value<uint32_t>(req,40), tail = 44 + ((len+3) & ~size_t(3));
    if (len < 9 || tail+40 != req.size() || read_value<uint64_t>(req,tail) ||
        read_value<uint64_t>(req,tail+8) || read_value<uint32_t>(req,tail+20)) return bad_argument;
    if (req[52]) { missing = "IOSurface keyed attachment driver query"; return 0; }
    const auto it = port.surfaces.find(read_value<uint32_t>(req,44));
    if (it == port.surfaces.end() || it->second.released) return bad_argument;
    const auto& surface = it->second;
    const uint64_t address = read_value<uint64_t>(req,tail+24);
    const auto inline_capacity = read_value<uint32_t>(req,tail+16);
    const auto external_capacity = read_value<uint64_t>(req,tail+32);
    if (inline_capacity > 4096 || (address && inline_capacity) || bool(address) != bool(external_capacity)) return bad_argument;
    if (surface.object->attachments.empty()) return 0;
    const size_t bytes = 8 + size_t(surface.object->attachments_size);
    if (bytes > (address ? external_capacity : inline_capacity)) return 0xe00002db; // kIOReturnNoSpace
    inband.resize(bytes);
    auto word = [&](size_t at, uint32_t value) { std::memcpy(inband.data()+at,&value,4); };
    word(4,surface.object->attachment_generation);
    word(8,0xd3);
    word(12,0x81000000 | uint32_t(surface.object->attachments.size()));
    size_t at = 16, next_object = 1;
    for (const auto& [key,value] : surface.object->attachments) {
        word(at,0x08000000 | uint32_t(key.size()+1));
        at += 4;
        std::memcpy(inband.data()+at,key.data(),key.size());
        at += (key.size()+1+3) & ~size_t(3);
        ++next_object; // key symbol
        std::memcpy(inband.data()+at,value.bytes.data(),value.bytes.size());
        if (at+value.bytes.size() == bytes) word(at,read_value<uint32_t>(value.bytes,0) | 0x80000000);
        for (const size_t offset : value.references) {
            const auto ref = read_value<uint32_t>(value.bytes,offset);
            const size_t index = (ref & 0xffffff) + next_object-1;
            if (index > 0xffffff) return no_memory;
            word(at+offset,(ref & 0xff000000) | uint32_t(index));
        }
        at += value.bytes.size();
        next_object += value.object_count;
    }
    if (address) {
        if (!cpu.proc.mem.write(address,inband.data(),bytes)) return bad_argument;
        out_size = bytes;
        inband.clear();
    }
    return 0;
}

void change_surface_use(SurfaceObject& surface, unsigned category, bool add) {
    // 21D61 IOSurface 0xfffffff029cf92c8/93a4 use the two 32-bit
    // counters in the shared state, independently of the holder count.
    auto* count = reinterpret_cast<uint32_t*>(surface.storage->state + 0x18 + 4 * category);
    std::atomic_ref<uint32_t> value(*count);
    if (add) value.fetch_add(1, std::memory_order_acq_rel);
    else value.fetch_sub(1, std::memory_order_acq_rel);
}

SurfaceSendRight::~SurfaceSendRight() {
    if (holds_use) change_surface_use(*surface, 0, false);
}

Port::Surface::~Surface() {
    if (object)
        for (unsigned category = 0; category < 2; ++category)
            if (uses[category]) change_surface_use(*object, category, false);
}

Port::Surface& Port::Surface::operator=(Surface&& other) noexcept {
    if (this == &other) return *this;
    Surface previous(std::move(other));
    std::swap(static_cast<SurfaceMemory&>(*this), static_cast<SurfaceMemory&>(previous));
    object.swap(previous.object);
    std::swap(readers, previous.readers); std::swap(writers, previous.writers);
    std::swap(released, previous.released); std::swap(uses, previous.uses);
    return *this;
}

namespace {
bool release_surface_binding(GuestMemory& memory, Port::Surface& surface) {
    if (!unmap_surface_memory(memory, surface)) return false;
    for (unsigned category = 0; category < 2; ++category) {
        if (surface.uses[category]) change_surface_use(*surface.object, category, false);
        surface.uses[category] = 0;
    }
    return true;
}
}

bool close_surface_connection(GuestMemory& memory, Port& port) {
    bool ok = true;
    for (auto it = port.surfaces.begin(); it != port.surfaces.end();) {
        if (release_surface_binding(memory, it->second)) it = port.surfaces.erase(it);
        else { ok = false; ++it; }
    }
    for (auto it = port.retired_surfaces.begin(); it != port.retired_surfaces.end();) {
        auto& pending = it->second;
        std::erase_if(pending, [&](auto& surface) {
            if (release_surface_binding(memory, surface)) return true;
            ok = false;
            return false;
        });
        if (pending.empty()) it = port.retired_surfaces.erase(it);
        else ++it;
    }
    if (ok) {
        port.io_surface_listeners.clear();
        port.io_connection_closed = true;
    }
    return ok;
}

uint32_t import_surface(Cpu& cpu, Port& port, const std::shared_ptr<SurfaceObject>& object,
                        std::array<uint8_t, surface_reply_size>& out) {
    // 21D61 IOSurfaceRootUserClient 0xfffffff029d0de24: return an existing
    // client marker, otherwise create a new task-local view of the same object.
    out = object->description;
    auto put = [&](size_t at, auto value) { std::memcpy(out.data()+at, &value, sizeof value); };
    if (port.surfaces.contains(object->id)) {
        put(0, UINT64_MAX);
        return 0;
    }
    SurfaceMemory memory;
    if (!map_surface_memory(cpu.proc.mem, object->storage, memory)) return no_memory;
    SurfaceMappingRollback rollback{cpu.proc.mem, memory};
    try { port.surfaces.emplace(object->id, Port::Surface{memory, object}); }
    catch (const std::bad_alloc&) { return no_memory; }
    put(0, memory.address); put(8, memory.state); put(0x10, memory.client_state);
    rollback.committed = true;
    return 0;
}

bool surface_ledger(const IpcDomain& domain, uint32_t pid, SurfaceLedger& result) {
    // Each mapping contributes its mapped bytes, but ownership and physical
    // residency belong to the single IOSurface object even after client exit.
    for (const auto& reference : domain.surface_connections) {
        const auto port = reference.lock();
        if (!port || port->io_connection_closed || port->io_owner_pid != pid) continue;
        for (const auto& [id, surface] : port->surfaces)
            if (surface.object->ledger_owner) result.mapped_pixel_bytes += surface.pixel_size;
        for (const auto& [id, pending] : port->retired_surfaces)
            for (const auto& surface : pending)
                if (surface.object->ledger_owner) result.mapped_pixel_bytes += surface.pixel_size;
    }
    for (const auto& reference : domain.surface_objects) {
        const auto surface = reference.lock();
        if (!surface || surface->ledger_owner != pid) continue;
        if (surface->ledger_owner_identity) {
            const auto owner = domain.live_tasks.find(pid);
            const auto& identity = *surface->ledger_owner_identity;
            if (owner == domain.live_tasks.end() || owner->second->exiting ||
                owner->second->unique_id != identity.unique_id ||
                owner->second->pid_version != identity.pid_version) continue;
        }
        uint64_t resident = 0, wired = 0;
        if (!GuestMemory::shared_object_residency(surface->storage->pixel_object, 0,
                surface->storage->pixel_size, resident, wired)) return false;
        const auto nonvolatile = surface->purgeable ? wired : resident;
        const bool counted = surface->ledger_tag == 0 || (!surface->no_footprint && surface->ledger_tag != 2);
        if (counted) result.footprint_bytes += nonvolatile;
        const auto primary = counted || surface->ledger_tag == 2 ? nonvolatile : 0;
        result.nonvolatile[surface->ledger_tag] += primary;
        result.other[surface->ledger_tag] += resident - primary;
    }
    return true;
}

uint32_t surface_trap(Cpu& cpu, Port& port, std::string& missing) {
    if (port.io_owner_pid != cpu.proc.pid) { missing = "IOSurface trap across tasks"; return 0; }
    const auto index = cpu.x(1);
    if (index > 5) {
        missing = "IOSurface user client trap " + std::to_string(index); return 0;
    }
    if (port.io_connection_closed || cpu.x(2) > UINT32_MAX) return bad_argument;
    const auto id = uint32_t(cpu.x(2));
    if (index == 5) {
        // kext 0xfffffff029d0d7c0 drops the retired reference from the
        // connection's pending-release list after userspace disposes wrappers.
        auto pending = port.retired_surfaces.find(id);
        if (pending == port.retired_surfaces.end() || pending->second.empty()) return bad_argument;
        if (!release_surface_binding(cpu.proc.mem, pending->second.front())) {
            missing = "IOSurface release of modified guest mapping"; return 0;
        }
        pending->second.pop_front();
        if (pending->second.empty()) port.retired_surfaces.erase(pending);
        return 0;
    }
    const auto it = port.surfaces.find(id);
    if (it == port.surfaces.end()) return bad_argument;
    auto& surface = it->second;
    if (index == 0 || index == 1) {
        // 21D61 0xfffffff029d0ec70/ed98: two saturating per-client
        // counts. Only first use / last unuse update the surface's shared
        // 32-bit counts at state+0x18, observed by IOSurfaceIsInUse.
        const uint32_t kind = uint32_t(cpu.x(3));
        if (kind > 1) return bad_argument;
        auto& count = surface.uses[kind];
        const auto old = count;
        if (index == 0) { if (count != UINT32_MAX) ++count; }
        else if (count) --count;
        if (bool(old) != bool(count)) change_surface_use(*surface.object, kind, count != 0);
        return 0;
    }
    if (index == 4) { // kext 0xfffffff029d0d934 moves the active ref to the release list.
        try { port.retired_surfaces[id].push_back(std::move(surface)); }
        catch (const std::bad_alloc&) { return no_memory; }
        port.retired_surfaces[id].back().released = true;
        port.surfaces.erase(it);
        return 0;
    }
    const uint64_t options = cpu.x(3);
    if (options & ~3ull) { missing = "IOSurface lock options " + std::to_string(options); return 0; }
    // 21D61 kext 0xfffffff029cf6e84 and 0xfffffff029cf73d4 maintain
    // separate reader/writer depths. A write lock advances the seed; write
    // unlock increments the second shared counter. Both copy out the seed.
    const bool ro = options & 1;
    uint32_t& depth = ro ? surface.readers : surface.writers;
    if (index == 2) {
        ++depth;
        if (!ro) ++surface.object->seed;
    } else {
        if (!depth) return bad_argument;
        --depth;
        if (!ro) ++surface.object->write_unlocks;
    }
    if (!cpu.proc.mem.store(surface.state+12, surface.object->seed) ||
        !cpu.proc.mem.store(surface.state+16, surface.object->write_unlocks)) {
        missing = "IOSurface shared status mapping unavailable"; return 0;
    }
    return cpu.proc.mem.store(cpu.x(4), surface.object->seed) ? 0 : 14; // kext uses BSD copyout()
}
}
