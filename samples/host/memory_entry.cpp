// Direct host test of named VM objects. No runner, dyld cache or guest shim.
// XNU-10002.81.5 vm_map_copy_extract(copy=false), vm_map_query_volatile,
// vm_object_purgable_control and the allocating task's purgeable ledger.
#include "guest_memory.h"
#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "memory entry backing line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

using ipa::GuestMemory;
using ipa::MemoryEntryBacking;
constexpr uint64_t page = GuestMemory::kPage;
constexpr uint64_t origin = GuestMemory::kCacheEnd + 16 * page;
constexpr int read = ipa::kProtRead, write = ipa::kProtWrite, rw = read | write;

static int map_entry(GuestMemory& memory, uint64_t address, uint64_t size,
                     const std::shared_ptr<MemoryEntryBacking>& entry, int current = rw, int maximum = rw) {
    std::string unsupported;
    const uint64_t expected = address;
    CHECK(memory.map_memory_entry(address, size, entry, 0, current, maximum, false, unsupported) == 0);
    CHECK(unsupported.empty() && address == expected);
    return 0;
}

static int change(GuestMemory& memory, uint64_t address, int requested, int previous) {
    std::string unsupported;
    CHECK(memory.purgable_control(address, 0, requested, unsupported) == 0);
    CHECK(unsupported.empty() && requested == previous);
    return 0;
}

static int state_is(GuestMemory& memory, uint64_t address, int expected) {
    std::string unsupported;
    int state = -1;
    CHECK(memory.purgable_control(address, 1, state, unsupported) == 0);
    CHECK(unsupported.empty() && state == expected);
    return 0;
}

static int ordinary_lifetime() {
    auto source = std::make_unique<GuestMemory>();
    GuestMemory receiver;
    CHECK(source->map(origin, 3 * page, rw, "vm_map"));
    std::vector<uint8_t> bytes(3 * page);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = uint8_t(i * 29 + i / 257);
    CHECK(source->write(origin, bytes.data(), bytes.size()));
    std::shared_ptr<MemoryEntryBacking> entry;
    std::string unsupported;
    int allowed = -1;
    CHECK(source->export_memory_entry(origin + page, 2 * page, rw, false, entry, allowed, unsupported) == 0);
    CHECK(unsupported.empty() && allowed == rw && entry && entry->size == 2 * page);
    CHECK(source->region_at(origin + page)->anonymous_section);
    CHECK(map_entry(receiver, origin, 2 * page, entry) == 0);
    CHECK(receiver.load<uint8_t>(origin + 17) == bytes[page + 17]);
    CHECK(source->store<uint8_t>(origin + page + 17, 0x31));
    CHECK(receiver.load<uint8_t>(origin + 17) == 0x31);
    CHECK(receiver.store<uint8_t>(origin + page + 5, 0x73));
    CHECK(source->load<uint8_t>(origin + 2 * page + 5) == 0x73);
    CHECK(source->unmap(origin, 3 * page));
    CHECK(source->map(origin, 3 * page, rw, "vm_map"));
    const uint8_t replacement = 0xcc;
    CHECK(source->store<uint8_t>(origin + page + 17, replacement));
    CHECK(receiver.load<uint8_t>(origin + 17) == 0x31);

    // Export an alias, then remove every mapping and the original task. The
    // new entry alone must keep bytes and object offsets alive.
    std::shared_ptr<MemoryEntryBacking> retained;
    CHECK(receiver.export_memory_entry(origin, 2 * page, rw, false, retained, allowed, unsupported) == 0);
    CHECK(unsupported.empty() && retained);
    entry.reset();
    CHECK(receiver.unmap(origin, 2 * page));
    source.reset();
    CHECK(map_entry(receiver, origin + 4 * page, 2 * page, retained) == 0);
    retained.reset();
    CHECK(receiver.load<uint8_t>(origin + 4 * page + 17) == 0x31);
    CHECK(receiver.load<uint8_t>(origin + 5 * page + 5) == 0x73);
    CHECK(receiver.unmap(origin + 4 * page, 2 * page));
    std::puts("memory entry backing: ordinary objects survive source reuse, task exit and port release");
    return 0;
}

static int permissions() {
    GuestMemory source, receiver;
    CHECK(source.map(origin, 2 * page, rw, "vm_map"));
    CHECK(source.store<uint8_t>(origin, 0x69));
    CHECK(source.protect(origin, page, read));
    std::string unsupported;
    std::shared_ptr<MemoryEntryBacking> entry;
    int allowed = -1;
    CHECK(source.export_memory_entry(origin, page, rw, false, entry, allowed, unsupported) == 2);
    CHECK(!entry && unsupported.empty());
    CHECK(source.export_memory_entry(origin, page, rw, true, entry, allowed, unsupported) == 0);
    CHECK(entry && allowed == read && unsupported.empty());
    // This XNU path accepts current R / maximum NONE independently. A later
    // non-mask export requires both cur and max; IS_MASK consults current only.
    CHECK(map_entry(receiver, origin, page, entry, read, 0) == 0);
    CHECK(receiver.load<uint8_t>(origin) == 0x69 && !receiver.store<uint8_t>(origin, 1));
    std::shared_ptr<MemoryEntryBacking> second;
    CHECK(receiver.export_memory_entry(origin, page, read, false, second, allowed, unsupported) == 2);
    CHECK(!second && unsupported.empty());
    CHECK(receiver.export_memory_entry(origin, page, read, true, second, allowed, unsupported) == 0);
    CHECK(second && allowed == read && unsupported.empty());
    uint64_t target = origin + 4 * page;
    CHECK(receiver.map_memory_entry(target, page, second, 0, rw | ipa::kProtExec, rw | ipa::kProtExec,
                                     false, unsupported) == 2);
    CHECK(receiver.map_memory_entry(target, page, second, 0, read | ipa::kProtExec, read | ipa::kProtExec,
                                     false, unsupported) == 0 && !unsupported.empty());
    CHECK(!receiver.region_at(target));
    unsupported.clear();
    CHECK(source.protect(origin, page, 0));
    second.reset();
    CHECK(source.export_memory_entry(origin, page, rw, true, second, allowed, unsupported) == 2);
    CHECK(!second && unsupported.empty());
    CHECK(source.export_memory_entry(origin, page, 0, false, second, allowed, unsupported) == 0);
    CHECK(second && allowed == 0 && unsupported.empty());
    CHECK(map_entry(receiver, target, page, second, 0, 0) == 0);
    CHECK(!receiver.load<uint8_t>(target));
    CHECK(source.export_memory_entry(origin + 2 * page, page, read, false, second, allowed, unsupported) == 1);
    target = origin + 8 * page;
    CHECK(receiver.map_memory_entry(target, 2 * page, entry, 0, read, read, false, unsupported) == 0);
    CHECK(!unsupported.empty() && !receiver.region_at(target));
    std::puts("memory entry backing: current/max checks, mask-zero and unimplemented boundaries verified");
    return 0;
}

static int concurrent_private_export() {
    GuestMemory source, receiver;
    constexpr uint64_t size = 4 * 1024 * 1024;
    CHECK(source.map(origin, size, rw, "vm_map"));
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};
    std::atomic<uint64_t> completed{0};
    bool writer_ok = true;
    std::thread writer([&] {
        for (uint64_t i = 0; i < size / sizeof(uint64_t) && !stop.load(); ++i) {
            if (!source.store<uint64_t>(origin + i * sizeof(uint64_t), i + 1)) { writer_ok = false; break; }
            completed.store(i + 1);
        }
        finished = true;
    });
    while (completed.load() < 128 && !finished.load()) std::this_thread::yield();
    std::shared_ptr<MemoryEntryBacking> entry;
    std::string unsupported;
    int allowed = 0;
    const int result = source.export_memory_entry(origin, size, rw, false, entry, allowed, unsupported);
    stop = true;
    writer.join();
    CHECK(writer_ok && result == 0 && entry && unsupported.empty());
    CHECK(map_entry(receiver, origin, size, entry) == 0);
    // Each acknowledged append writes a distinct slot, so a write lost while
    // copying the private allocation cannot be hidden by a later overwrite.
    std::vector<uint64_t> observed(size_t(completed.load()));
    CHECK(receiver.read(origin, observed.data(), observed.size() * sizeof(uint64_t)));
    for (size_t i = 0; i < observed.size(); ++i) CHECK(observed[i] == i + 1);
    std::puts("memory entry backing: concurrent private export retains every acknowledged write");
    return 0;
}

static int purgeable_sharing() {
    GuestMemory owner, first, second;
    CHECK(owner.map(origin, 3 * page, rw, "vm_map", false, 7, 0, true));
    GuestMemory::VmPageCounts empty, live;
    CHECK(owner.count_purgeable_pages(empty) && !empty.ledger_nonvolatile);
    CHECK(owner.store<uint8_t>(origin, 0x19) && owner.store<uint8_t>(origin + 2 * page, 0x31));
    CHECK(owner.count_purgeable_pages(live) && live.ledger_nonvolatile == 2 * page);
    std::shared_ptr<MemoryEntryBacking> partial, whole;
    std::string unsupported;
    int allowed = 0;
    CHECK(owner.export_memory_entry(origin, 2 * page, rw, true, partial, allowed, unsupported) == 0);
    CHECK(unsupported.empty() && partial && allowed == rw);
    CHECK(owner.export_memory_entry(origin, 3 * page, rw, true, whole, allowed, unsupported) == 0);
    CHECK(unsupported.empty() && whole);
    CHECK(map_entry(first, origin, 2 * page, partial) == 0);
    CHECK(change(first, origin, 1, 0) == 0 && state_is(owner, origin + 2 * page, 1) == 0);
    GuestMemory::VmPageCounts received;
    CHECK(first.count_purgeable_pages(received));
    CHECK(received.volatile_virtual == 2 * page && received.volatile_resident == 2 * page);
    CHECK(received.volatile_pmap == 0 && !received.ledger_volatile && !received.ledger_nonvolatile);
    CHECK(owner.unmap(origin, 3 * page));
    GuestMemory::VmPageCounts unmapped_owner;
    CHECK(owner.count_purgeable_pages(unmapped_owner));
    CHECK(unmapped_owner.ledger_volatile == 2 * page && !unmapped_owner.volatile_virtual);
    // New private storage at the old VA must not become an alias or be purged.
    CHECK(owner.map(origin, 3 * page, rw, "vm_map"));
    CHECK(owner.store<uint8_t>(origin, 0xcc));
    CHECK(map_entry(second, origin, 3 * page, whole) == 0);
    partial.reset();
    whole.reset();
    CHECK(second.load<uint8_t>(origin + 2 * page) == 0x31);
    CHECK(first.load<uint8_t>(origin) == 0x19);

    // Two mappings of a wired physical page still charge just one owner page.
    CHECK(first.wire_pages(origin, page, true) == 0);
    CHECK(second.wire_pages(origin, page, true) == 0);
    GuestMemory::VmPageCounts wired;
    CHECK(owner.count_purgeable_pages(wired));
    CHECK(wired.ledger_nonvolatile == page && wired.ledger_volatile == page);
    int requested = 2;
    CHECK(first.purgable_control(origin, 0, requested, unsupported) == 0 && !unsupported.empty());
    unsupported.clear();
    CHECK(state_is(first, origin, 1) == 0 && second.load<uint8_t>(origin + 2 * page) == 0x31);
    CHECK(second.wire_pages(origin, page, false) == 0);
    GuestMemory::VmPageCounts still_wired;
    CHECK(owner.count_purgeable_pages(still_wired) && still_wired.ledger_nonvolatile == page);
    CHECK(first.wire_pages(origin, page, false) == 0);
    CHECK(change(first, origin, 2, 1) == 0 && state_is(second, origin, 2) == 0);
    GuestMemory::VmPageCounts purged_owner, purged_alias;
    CHECK(owner.count_purgeable_pages(purged_owner) && !purged_owner.ledger_volatile && !purged_owner.ledger_nonvolatile);
    CHECK(second.count_purgeable_pages(purged_alias) && !purged_alias.volatile_resident && !purged_alias.volatile_pmap);
    CHECK(first.load<uint8_t>(origin) == 0 && second.load<uint8_t>(origin + 2 * page) == 0);
    CHECK(owner.load<uint8_t>(origin) == 0xcc);
    CHECK(change(second, origin, 0, 2) == 0);
    GuestMemory::VmPageCounts reloaded;
    CHECK(owner.count_purgeable_pages(reloaded) && reloaded.ledger_nonvolatile == 2 * page);

    // Concurrent first faults in different maps must commit one physical page
    // and count one zero-fill. Writes target different bytes of that page.
    CHECK(change(first, origin, 2, 0) == 0);
    uint64_t before_zero = 0, before_purge = 0;
    owner.add_vm_events(before_zero, before_purge);
    first.add_vm_events(before_zero, before_purge);
    second.add_vm_events(before_zero, before_purge);
    std::atomic<unsigned> ready{0};
    bool a = false, b = false;
    std::thread thread([&] {
        ready.fetch_add(1);
        while (ready.load() != 2) std::this_thread::yield();
        a = first.store<uint8_t>(origin, 0x42);
    });
    ready.fetch_add(1);
    while (ready.load() != 2) std::this_thread::yield();
    b = second.store<uint8_t>(origin + 1, 0x57);
    thread.join();
    CHECK(a && b && first.load<uint8_t>(origin + 1) == 0x57 && second.load<uint8_t>(origin) == 0x42);
    uint64_t after_zero = 0, after_purge = 0;
    owner.add_vm_events(after_zero, after_purge);
    first.add_vm_events(after_zero, after_purge);
    second.add_vm_events(after_zero, after_purge);
    CHECK(after_zero == before_zero + 1 && after_purge == before_purge);
    GuestMemory::VmPageCounts physical;
    CHECK(first.count_vm_pages(physical) && second.count_vm_pages(physical));
    CHECK(physical.active == 1 && !physical.wired);
    CHECK(first.unmap(origin, 2 * page) && second.unmap(origin, 3 * page));
    GuestMemory::VmPageCounts released;
    CHECK(owner.count_purgeable_pages(released) && !released.ledger_volatile && !released.ledger_nonvolatile);
    std::puts("memory entry backing: shared purge, owner ledger, wiring and simultaneous first faults verified");
    return 0;
}

static int purgeable_port_only() {
    auto source = std::make_unique<GuestMemory>();
    GuestMemory receiver;
    CHECK(source->map(origin, page, rw, "vm_map", false, 7, 0, true));
    CHECK(source->store<uint8_t>(origin, 0x67));
    std::shared_ptr<MemoryEntryBacking> entry;
    std::string unsupported;
    int allowed = 0;
    CHECK(source->export_memory_entry(origin, page, rw, false, entry, allowed, unsupported) == 0);
    CHECK(entry && unsupported.empty());
    CHECK(source->unmap(origin, page));
    source.reset();
    GuestMemory::VmPageCounts port_only;
    GuestMemory::add_cache_pages(port_only);
    CHECK(port_only.active == 1 && !port_only.wired);
    CHECK(map_entry(receiver, origin, page, entry) == 0);
    entry.reset();
    CHECK(receiver.load<uint8_t>(origin) == 0x67);
    CHECK(change(receiver, origin, 2, 0) == 0 && receiver.load<uint8_t>(origin) == 0);
    GuestMemory::VmPageCounts ledger;
    CHECK(receiver.count_purgeable_pages(ledger) && !ledger.ledger_volatile && !ledger.ledger_nonvolatile);
    CHECK(receiver.unmap(origin, page));
    GuestMemory::VmPageCounts no_references;
    GuestMemory::add_cache_pages(no_references);
    CHECK(!no_references.active && !no_references.wired && !no_references.purgeable);
    return 0;
}

static int wired_page_statistics() {
    GuestMemory owner, receiver;
    CHECK(owner.map(origin, page, rw, "vm_map", false, 7, 0, true));
    CHECK(owner.store<uint8_t>(origin, 9));
    std::shared_ptr<MemoryEntryBacking> entry;
    std::string unsupported;
    int allowed = 0;
    CHECK(owner.export_memory_entry(origin, page, rw, false, entry, allowed, unsupported) == 0);
    CHECK(entry && unsupported.empty() && map_entry(receiver, origin, page, entry) == 0);
    CHECK(receiver.load<uint8_t>(origin) == 9);
    CHECK(owner.wire_pages(origin, page, true) == 0);
    CHECK(change(owner, origin, 1, 0) == 0);
    GuestMemory::VmPageCounts wired;
    CHECK(owner.count_vm_pages(wired) && receiver.count_vm_pages(wired));
    CHECK(wired.wired == 1 && !wired.active && !wired.purgeable);
    CHECK(owner.wire_pages(origin, page, false) == 0);
    GuestMemory::VmPageCounts upgraded;
    CHECK(owner.count_vm_pages(upgraded));
    CHECK(upgraded.active == 1 && upgraded.purgeable == 1 && !upgraded.wired);
    // A later alias can reveal wiring after the first map counted an active
    // volatile page. Upgrade that same physical page and undo its purgeable
    // contribution instead of retaining both accounting categories.
    CHECK(receiver.wire_pages(origin, page, true) == 0);
    CHECK(receiver.count_vm_pages(upgraded));
    CHECK(upgraded.wired == 1 && !upgraded.active && !upgraded.purgeable);
    CHECK(receiver.wire_pages(origin, page, false) == 0);
    return 0;
}

static int ordinary_port_statistics(bool sparse) {
    auto source = std::make_unique<GuestMemory>();
    GuestMemory receiver;
    const uint64_t size = sparse ? uint64_t{256} * 1024 * 1024 : 3 * page;
    CHECK(source->map(origin, size, rw, "vm_map"));
    CHECK(source->store<uint8_t>(origin, 0x17));
    CHECK(source->store<uint8_t>(origin + size - page, 0x29));
    std::shared_ptr<MemoryEntryBacking> entry;
    std::string unsupported;
    int allowed = 0;
    CHECK(source->export_memory_entry(origin, size, rw, false, entry, allowed, unsupported) == 0);
    CHECK(entry && unsupported.empty() && allowed == rw);
    CHECK(source->unmap(origin, size));
    source.reset();
    GuestMemory::VmPageCounts retained;
    GuestMemory::add_cache_pages(retained);
    // Migrating a small private object copies every page. A pre-existing
    // sparse section must retain only its two actual touched physical pages.
    CHECK(retained.active == (sparse ? 2 : 3) && !retained.wired && !retained.purgeable);
    CHECK(map_entry(receiver, origin, size, entry) == 0);
    CHECK(receiver.load<uint8_t>(origin) == 0x17 && receiver.load<uint8_t>(origin + size - page) == 0x29);
    CHECK(receiver.load<uint8_t>(origin + page) == 0);
    GuestMemory::VmPageCounts mapped;
    CHECK(receiver.count_vm_pages(mapped));
    GuestMemory::add_cache_pages(mapped);
    CHECK(mapped.active == 3 && !mapped.wired); // object and alias counted once
    CHECK(receiver.unmap(origin, size));
    GuestMemory::VmPageCounts unmapped;
    GuestMemory::add_cache_pages(unmapped);
    CHECK(unmapped.active == 3);
    entry.reset();
    GuestMemory::VmPageCounts released;
    GuestMemory::add_cache_pages(released);
    CHECK(!released.active && !released.wired);
    return 0;
}

int main() {
    CHECK(ordinary_lifetime() == 0);
    CHECK(permissions() == 0);
    CHECK(concurrent_private_export() == 0);
    CHECK(purgeable_sharing() == 0);
    CHECK(purgeable_port_only() == 0);
    CHECK(wired_page_statistics() == 0);
    CHECK(ordinary_port_statistics(false) == 0);
    CHECK(ordinary_port_statistics(true) == 0);
    std::puts("memory entry backing: lifetime, cross-map sharing, purgeable state and accounting verified");
    return 0;
}
