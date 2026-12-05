// Windows commit charge is independent of a guest's reserved address space.
#include "guest_memory.h"
#include "layout.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static uint64_t committed(const ipa::GuestMemory& memory, uint64_t start, uint64_t size) {
    uint64_t bytes = 0;
    uint8_t* end = memory.ptr(start + size);
    for (auto* p = memory.ptr(start); p < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(p, &info, sizeof info)) return UINT64_MAX;
        auto* next = static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize;
        if (next > end) next = end;
        if (info.State == MEM_COMMIT) bytes += next - p;
        p = next;
    }
    return bytes;
}

int main() {
    using namespace ipa;
    GuestMemory memory;
    constexpr uint64_t gib = uint64_t{1} << 30, size = 36 * gib, page = GuestMemory::kPage;
    const auto base = memory.map_anywhere(size, layout::kMmapBase, 2 * gib, layout::kJumboMapEnd,
                                          kProtNone, "vm_map");
    CHECK(base && !(*base % (2 * gib)));
    const uint64_t start = *base, mid = start + size / 2, last = start + size - page;
    CHECK(!committed(memory, start, size));
    CHECK(!memory.store<uint8_t>(start, 1));
    CHECK(memory.protect(start, size, kProtRead | kProtWrite));
    CHECK(memory.permits(start, size, kProtRead | kProtWrite));
    CHECK(!committed(memory, start, size));
    bool a = false, b = false;
    std::thread t([&]{ a = memory.store<uint8_t>(start, 17); });
    b = memory.store<uint8_t>(start + 1, 20);
    t.join();
    CHECK(a && b && memory.store<uint8_t>(mid, 18) && memory.store<uint8_t>(last, 19));
    CHECK(committed(memory, start, size) == 3 * page);
    CHECK(memory.task_usage().virtual_size == size && memory.task_usage().internal == 3 * page);
    CHECK(memory.protect(start, size, kProtNone) && !memory.load<uint8_t>(mid));
    CHECK(memory.protect(start, size, kProtRead));
    CHECK(memory.load<uint8_t>(start) == 17 && memory.load<uint8_t>(last) == 19);
    CHECK(!memory.store<uint8_t>(mid, 0) && memory.load<uint8_t>(mid) == 18);
    CHECK(memory.unmap(mid, page) && !memory.load<uint8_t>(mid));
    CHECK(memory.map(mid, page, kProtRead | kProtWrite, "vm_map", true));
    CHECK(memory.load<uint8_t>(mid) == 0 && memory.load<uint8_t>(start + 1) == 20);
    CHECK(memory.unmap(start, size) && !committed(memory, start, size));
    constexpr uint64_t shared_size = gib / 4;
    const int rw = kProtRead | kProtWrite;
    CHECK(memory.map(start, shared_size, rw, "vm_map"));
    uint64_t shared = start + shared_size, old = start + page, donor = shared + page;
    int current = 0, maximum = 0;
    std::string unsupported;
    CHECK(memory.store<uint8_t>(old, 17));
    CHECK(!memory.remap_shared(shared, old, page, false, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(shared) == 17);
    CHECK(memory.map(donor, page, rw, "vm_map") && memory.store<uint8_t>(donor, 91));
    CHECK(!memory.remap_copy(old, donor, page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(old) == 91 && memory.load<uint8_t>(shared) == 17);
    CHECK(memory.store<uint8_t>(old, 54) && memory.load<uint8_t>(shared) == 17 && memory.load<uint8_t>(donor) == 91);
    // The copy overlaps the shared pages it replaces.
    uint64_t pair = donor + page;
    CHECK(memory.store<uint8_t>(old + page, 61) && memory.store<uint8_t>(old + 2 * page, 62));
    CHECK(!memory.remap_shared(pair, old + page, 2 * page, false, current, maximum, unsupported) && unsupported.empty());
    CHECK(!memory.remap_copy(old + 2 * page, old + page, 2 * page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(old + 2 * page) == 61 && memory.load<uint8_t>(old + 3 * page) == 62);
    CHECK(memory.load<uint8_t>(pair) == 61 && memory.load<uint8_t>(pair + page) == 62);
    CHECK(memory.store<uint8_t>(old + page, 63) && memory.load<uint8_t>(pair) == 63 && memory.load<uint8_t>(old + 2 * page) == 61);
    // Reusable pages keep their place in the object.
    CHECK(memory.advise_reusable(start, start + page, 7) == true);
    CHECK(memory.store<uint8_t>(start, 5) && memory.load<uint8_t>(start) == 5);
    // A read-only object has one section view for every page.
    uint64_t constant = pair + 2 * page, second_view = constant + page;
    const uint8_t seven = 7;
    CHECK(memory.map(constant, page, kProtRead, "vm_map", false, kProtRead) && memory.write_force(constant, &seven, 1));
    CHECK(!memory.remap_shared(second_view, constant, page, false, current, maximum, unsupported) && unsupported.empty());
    GuestMemory::VmPageCounts before, after;
    CHECK(memory.load<uint8_t>(constant) == 7 && memory.load<uint8_t>(second_view) == 7 && memory.count_vm_pages(before));
    CHECK(!memory.remap_copy(constant, donor, page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(constant) == 91 && memory.load<uint8_t>(second_view) == 7);
    CHECK(memory.count_vm_pages(after) && after.active == before.active + 1);
    std::puts("private copies replace shared pages without changing their other mappings");
    CHECK(memory.unmap(start, shared_size) && memory.unmap(shared, second_view + page - shared));
    uint64_t jit = 0, second = UINT64_MAX;
    CHECK(memory.map_jit(size, layout::kMainImage, layout::kAppMapEnd, 7, 64, jit) == 12);
    constexpr uint64_t jit_size = gib / 2 + 2 * page, span = jit_size - 3 * page;
    CHECK(!memory.map_jit(jit_size, layout::kMainImage, layout::kJumboMapEnd, 7, 64, jit));
    CHECK(jit >= layout::kMainImage && jit + page <= layout::kJumboMapEnd && !(jit % page));
    CHECK(memory.region_at(jit)->alias == 64 && memory.permits(jit, page, kProtExec));
    CHECK(memory.map_jit(page, layout::kMainImage, layout::kJumboMapEnd, 7, 64, second) == 22);
    uint64_t alias = 0, again = 0;
    CHECK(memory.store<uint8_t>(jit + page, 17));
    CHECK(!memory.remap_shared(alias, jit + page, span, false, current, maximum, unsupported,
                               true, true, page - 1, layout::kJumboMapEnd) && unsupported.empty());
    CHECK(current == 7 && maximum == 7 && committed(memory, alias, span) == 0);
    CHECK(memory.load<uint8_t>(alias) == 17);
    CHECK(memory.store<uint8_t>(alias + span - page, 42) && memory.load<uint8_t>(jit + span) == 42);
    CHECK(committed(memory, alias, span) == 2 * page && committed(memory, jit, jit_size) == 2 * page);
    GuestMemory::VmPageCounts physical;
    CHECK(memory.count_vm_pages(physical) && physical.active == 2 && !physical.wired);
    CHECK(memory.task_usage().internal == 4 * page);
    CHECK(!memory.wire_pages(jit + page, page, true) && !memory.wire_pages(alias, page, true));
    physical = {};
    CHECK(memory.count_vm_pages(physical) && physical.active == 1 && physical.wired == 1);
    CHECK(!memory.wire_pages(alias, page, false) && !memory.wire_pages(jit + page, page, false));
    CHECK(memory.protect(alias, page, kProtRead) && !memory.store<uint8_t>(alias, 22));
    CHECK(!memory.remap_shared(again, alias, page, false, current, maximum, unsupported,
                               true, true, 0, layout::kJumboMapEnd));
    CHECK(current == kProtRead && maximum == 7 && memory.store<uint8_t>(jit + page, 19));
    CHECK(memory.unmap(jit, jit_size) && memory.unmap(alias, span));
    CHECK(memory.load<uint8_t>(again) == 19 && memory.unmap(again, page));
    std::puts("sparse JIT alias and re-alias share first-touch pages and survive source removal");
    CHECK(memory.map_jit(page, layout::kMainImage, layout::kJumboMapEnd, 7, 64, second) == 22 && second == UINT64_MAX);
    std::puts("JIT map succeeded once, second request rejected before and after unmap");
    std::printf("36 GiB virtual, initial commit 0, three touched pages %llu bytes, final commit 0\n",
                static_cast<unsigned long long>(3 * page));
}
