// XNU-10002.81.5 vm/vm_user.c::mach_make_memory_entry_internal and
// vm/vm_map.c::vm_map_enter_mem_object: a VM_SHARE entry retains VM objects;
// USE_DATA_ADDR saves the page offset, and IS_MASK intersects current access.
// No UIKit/window is needed. The first entry reproduces permission 0x500043
// from a VM_FLAGS_PURGABLE allocation, as used by WebKit SharedMemory.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *,
                                               memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "memory entry share line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { Share = 0x400000, UseData = 0x100000, IsMask = 0x40, ReturnData = 0x100000,
       AllocatePurgable = 2 };
enum { SharedDataMaskRW = Share | UseData | IsMask | VM_PROT_READ | VM_PROT_WRITE };
_Static_assert(SharedDataMaskRW == 0x500043, "observed permission bits");

static int one_send_ref(mach_port_t entry) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), entry, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS && count == 1;
}

static int map_rejected(mach_port_t task, mach_port_t entry, mach_vm_size_t size,
                        memory_object_offset_t offset, vm_prot_t current,
                        vm_prot_t maximum, kern_return_t expected) {
    mach_vm_address_t address = 0;
    CHECK(one_send_ref(entry));
    kern_return_t result = mach_vm_map(task, &address, size, 0, VM_FLAGS_ANYWHERE,
                                       entry, offset, FALSE, current, maximum, VM_INHERIT_NONE);
    if (result != expected) {
        fprintf(stderr, "memory entry share: map rejection got %d, expected %d\n", result, expected);
        return 1;
    }
    CHECK(one_send_ref(entry));
    return 0;
}

static int shared_lifetime(mach_port_t task, mach_vm_size_t page, int purgeable) {
    const mach_vm_size_t span = 2 * page, source_span = 3 * page, displacement = 37;
    mach_vm_address_t source = 0;
    const int flags = VM_FLAGS_ANYWHERE | (purgeable ? AllocatePurgable : 0);
    CHECK(mach_vm_allocate(task, &source, source_span, flags) == KERN_SUCCESS);
    unsigned char *original = (void *)source;
    for (mach_vm_size_t i = 0; i < source_span; ++i) original[i] = (unsigned char)(i * 29 + i / 257);
    memory_object_size_t size = page + 51;
    mach_port_t entry = MACH_PORT_NULL;
    printf("memory entry share: creating permission 0x500043 from %s source\n",
           purgeable ? "purgeable" : "ordinary"); fflush(stdout);
    CHECK(mach_make_memory_entry_64(task, &size, source + displacement,
                                    SharedDataMaskRW, &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(entry != MACH_PORT_NULL && size == span - displacement);

    mach_vm_address_t data_view = 0;
    CHECK(mach_vm_map(task, &data_view, size, 0, VM_FLAGS_ANYWHERE | ReturnData,
                      entry, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(data_view % page == displacement);
    unsigned char *data = (void *)data_view;
    CHECK(!memcmp(data, original + displacement, size));
    original[displacement + 11] ^= 0x5a;
    CHECK(data[11] == original[displacement + 11]);
    data[page + 3] ^= 0xa5;
    CHECK(original[displacement + page + 3] == data[page + 3]);

    // The entry owns references to its backing, not to a reusable source VA.
    CHECK(mach_vm_deallocate(task, source, source_span) == KERN_SUCCESS);
    mach_vm_address_t replacement = source;
    CHECK(mach_vm_allocate(task, &replacement, source_span, VM_FLAGS_FIXED) == KERN_SUCCESS);
    CHECK(replacement == source);
    memset((void *)replacement, 0xcc, source_span);
    mach_vm_address_t page_view = 0;
    CHECK(mach_vm_map(task, &page_view, span, 0, VM_FLAGS_ANYWHERE,
                      entry, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(page_view % page == 0);
    unsigned char *pages = (void *)page_view;
    CHECK(pages[0] == 0 && !memcmp(pages + displacement, data, size));
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    // Both mappings retain the shared object after the port is released.
    data[19] = 0x37;
    CHECK(pages[displacement + 19] == 0x37 && ((unsigned char *)replacement)[displacement + 19] == 0xcc);
    pages[displacement + page + 17] = 0x91;
    CHECK(data[page + 17] == 0x91);
    CHECK(mach_vm_deallocate(task, data_view - displacement, span) == KERN_SUCCESS);
    CHECK(pages[displacement + page + 17] == 0x91);
    CHECK(mach_vm_deallocate(task, page_view, span) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, replacement, source_span) == KERN_SUCCESS);
    printf("memory entry share: %s offset, sharing and independent backing lifetime verified\n",
           purgeable ? "purgeable" : "ordinary");
    return 0;
}

static int protection_mask(mach_port_t task, mach_vm_size_t page) {
    mach_vm_address_t source = 0;
    CHECK(mach_vm_allocate(task, &source, page, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    *(unsigned char *)source = 0x69;
    // Current R, maximum RW: IS_MASK must use current access, not maximum.
    CHECK(mach_vm_protect(task, source, page, FALSE, VM_PROT_READ) == KERN_SUCCESS);
    memory_object_size_t size = page;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, Share | UseData | VM_PROT_DEFAULT,
                                    &entry, MACH_PORT_NULL) == KERN_PROTECTION_FAILURE);
    size = page;
    CHECK(mach_make_memory_entry_64(task, &size, source, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(entry != MACH_PORT_NULL && size == page);
    mach_vm_address_t alias = 0;
    CHECK(map_rejected(task, entry, page, 0, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                       KERN_INVALID_RIGHT) == 0);
    // vm_map_enter_mem_object_helper checks each permission before bounds.
    CHECK(map_rejected(task, entry, page, page, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                       KERN_INVALID_RIGHT) == 0);
    CHECK(map_rejected(task, entry, page, page, VM_PROT_READ, VM_PROT_READ,
                       KERN_INVALID_ARGUMENT) == 0);
    CHECK(map_rejected(task, entry, page, 0, VM_PROT_DEFAULT | IsMask, VM_PROT_DEFAULT,
                       KERN_INVALID_RIGHT) == 0);
    CHECK(map_rejected(task, entry, page, 0, VM_PROT_DEFAULT, VM_PROT_DEFAULT | IsMask,
                       KERN_INVALID_RIGHT) == 0);

    // Current and maximum permissions have independent IS_MASK switches.
    const vm_prot_t currents[] = {VM_PROT_DEFAULT | IsMask, VM_PROT_READ, VM_PROT_DEFAULT | IsMask};
    const vm_prot_t maxima[] = {VM_PROT_READ, VM_PROT_DEFAULT | IsMask, VM_PROT_DEFAULT | IsMask};
    for (unsigned i = 0; i < sizeof(currents) / sizeof(*currents); ++i) {
        alias = 0;
        CHECK(mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                         currents[i], maxima[i], VM_INHERIT_NONE) == KERN_SUCCESS);
        CHECK(*(unsigned char *)alias == 0x69 && one_send_ref(entry));
        CHECK(mach_vm_protect(task, alias, page, FALSE, VM_PROT_DEFAULT) == KERN_PROTECTION_FAILURE);
        CHECK(mach_vm_deallocate(task, alias, page) == KERN_SUCCESS);
    }
    // An empty current mask is permitted; the R maximum still permits a
    // later protection change. There is no current-subset-of-maximum test.
    alias = 0;
    CHECK(mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                     VM_PROT_WRITE | IsMask, VM_PROT_READ, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(mach_vm_protect(task, alias, page, FALSE, VM_PROT_READ) == KERN_SUCCESS);
    CHECK(*(unsigned char *)alias == 0x69 && one_send_ref(entry));
    CHECK(mach_vm_deallocate(task, alias, page) == KERN_SUCCESS);
    alias = 0;
    CHECK(mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                     VM_PROT_READ, VM_PROT_NONE, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(*(unsigned char *)alias == 0x69 && one_send_ref(entry));
    // Extracting without IS_MASK requires both current and maximum access.
    mach_port_t narrow = MACH_PORT_NULL;
    size = page;
    CHECK(mach_make_memory_entry_64(task, &size, alias, Share | UseData | VM_PROT_READ,
                                    &narrow, MACH_PORT_NULL) == KERN_PROTECTION_FAILURE);
    size = page;
    CHECK(mach_make_memory_entry_64(task, &size, alias, Share | UseData | IsMask | VM_PROT_READ,
                                    &narrow, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, narrow) == KERN_SUCCESS);
    CHECK(mach_vm_protect(task, alias, page, FALSE, VM_PROT_READ) == KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_deallocate(task, alias, page) == KERN_SUCCESS);

    alias = 0;
    CHECK(mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                      VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(*(unsigned char *)alias == 0x69);
    CHECK(mach_vm_protect(task, alias, page, FALSE, VM_PROT_DEFAULT) == KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_deallocate(task, alias, page) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    CHECK(mach_vm_protect(task, source, page, FALSE, VM_PROT_NONE) == KERN_SUCCESS);
    size = page; entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_deallocate(task, source, page) == KERN_SUCCESS);
    puts("memory entry share: masks narrow current access and reject an empty intersection");
    return 0;
}

static int zero_size_and_wrong_object(mach_port_t task, mach_vm_size_t page) {
    mach_vm_address_t source = 0;
    CHECK(mach_vm_allocate(task, &source, page, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    memset((void *)source, 0x53, page);
    memory_object_size_t size = 0;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_INVALID_ARGUMENT);
    // Extraction rounds the complete [offset, offset + size) interval, so an
    // unaligned zero-length interval still selects its containing page.
    size = 0;
    CHECK(mach_make_memory_entry_64(task, &size, source + 37, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(size == page - 37 && one_send_ref(entry));
    CHECK(map_rejected(task, entry, 0, 0, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                       KERN_INVALID_ARGUMENT) == 0);
    mach_vm_address_t alias = 0;
    CHECK(mach_vm_map(task, &alias, 1, 0, VM_FLAGS_ANYWHERE | ReturnData,
                     entry, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(alias % page == 37 && *(unsigned char *)alias == 0x53 && one_send_ref(entry));
    CHECK(mach_vm_deallocate(task, alias - 37, page) == KERN_SUCCESS);

    // MAP_MEM_VM_SHARE entries are is_copy entries. Parent rejection must
    // precede the deliberately overflowing address interval below.
    mach_port_t child = MACH_PORT_NULL;
    size = 32;
    CHECK(one_send_ref(entry));
    CHECK(mach_make_memory_entry_64(task, &size, UINT64_MAX - 15, SharedDataMaskRW,
                                    &child, entry) == KERN_INVALID_ARGUMENT);
    CHECK(one_send_ref(entry));
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    // The 4K compatibility flags preserve only the 4K-aligned data offset,
    // while the actual mapping still uses the task's 16K pages.
    size = 0;
    CHECK(mach_make_memory_entry_64(task, &size, source + 0x1025,
                                    Share | 0x800000 | IsMask | VM_PROT_DEFAULT,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(size == page - 0x1000 && one_send_ref(entry));
    alias = 0;
    CHECK(mach_vm_map(task, &alias, 1, 0, VM_FLAGS_ANYWHERE | 0x800000, entry, 0, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(alias % page == 0x1000 && *(unsigned char *)alias == 0x53);
    CHECK(mach_vm_deallocate(task, alias - 0x1000, page) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, source, page) == KERN_SUCCESS);

    // A live ordinary port is neither a named entry nor a memory object.
    mach_port_t ordinary = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &ordinary) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, ordinary, ordinary, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(map_rejected(task, ordinary, page, 0, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                       KERN_INVALID_OBJECT) == 0);
    CHECK(mach_port_destroy(task, ordinary) == KERN_SUCCESS);
    puts("memory entry share: zero-size rounding, wrong objects, parent rejection and failure refs verified");
    return 0;
}

static unsigned char whole_pattern(mach_vm_size_t offset, mach_vm_size_t page) {
    return (unsigned char)(offset * 3 + offset / page * 57);
}

static int whole_bytes(mach_vm_address_t address, mach_vm_size_t span, mach_vm_size_t page) {
    const volatile unsigned char *bytes = (const volatile unsigned char *)address;
    for (mach_vm_size_t i = 0; i < span; ++i)
        if (bytes[i] != whole_pattern(i, page)) return 0;
    return 1;
}

static int whole_entry_and_port_lifetime(mach_port_t task, mach_vm_size_t page) {
    const mach_vm_size_t span = 3 * page;
    mach_vm_address_t source = 0;
    CHECK(mach_vm_allocate(task, &source, span, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    for (mach_vm_size_t i = 0; i < span; ++i) ((unsigned char *)source)[i] = whole_pattern(i, page);
    memory_object_size_t size = 2 * page;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source + 37, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(size == span - 37 && one_send_ref(entry));
    // No alias exists yet. Only the named-entry port retains the backing.
    CHECK(mach_vm_deallocate(task, source, span) == KERN_SUCCESS);
    mach_vm_address_t replacement = source;
    CHECK(mach_vm_allocate(task, &replacement, span, VM_FLAGS_FIXED) == KERN_SUCCESS && replacement == source);
    memset((void *)replacement, 0xcc, span);
    CHECK(map_rejected(task, entry, 0, 0, VM_PROT_DEFAULT, VM_PROT_DEFAULT,
                       KERN_INVALID_ARGUMENT) == 0);

    // Equal source/target page sizes map the whole copy-entry list. The
    // supplied nonzero offset and tiny initial size only constrain bounds.
    mach_vm_address_t whole = 0;
    CHECK(mach_vm_map(task, &whole, 1, 0, VM_FLAGS_ANYWHERE, entry, page + 11, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(whole % page == 0 && whole_bytes(whole, span, page) && one_send_ref(entry));
    // RETURN_DATA_ADDR uses the low page bits of offset + data_offset. It
    // changes the returned pointer, while the mapped list still starts at 0.
    mach_vm_address_t data = 0;
    CHECK(mach_vm_map(task, &data, 1, 0, VM_FLAGS_ANYWHERE | ReturnData, entry, page + 11, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(data % page == 48 && whole_bytes(data - 48, span, page) && one_send_ref(entry));
    CHECK(*(unsigned char *)data == whole_pattern(48, page));
    ((volatile unsigned char *)data)[2 * page + 13] = 0x8b;
    CHECK(((volatile unsigned char *)whole)[2 * page + 61] == 0x8b);
    for (mach_vm_size_t i = 0; i < span; ++i) CHECK(((volatile unsigned char *)replacement)[i] == 0xcc);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, whole, span) == KERN_SUCCESS);
    CHECK(((volatile unsigned char *)data)[2 * page + 13] == 0x8b);
    CHECK(mach_vm_deallocate(task, data - 48, span) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, replacement, span) == KERN_SUCCESS);
    puts("memory entry share: port-only lifetime, whole-entry maps and return-data offsets verified");
    return 0;
}

int main(void) {
    mach_port_t task = mach_task_self();
    mach_vm_size_t page = vm_page_size;
    CHECK(page > 37 && shared_lifetime(task, page, 1) == 0);
    CHECK(shared_lifetime(task, page, 0) == 0);
    CHECK(protection_mask(task, page) == 0);
    CHECK(zero_size_and_wrong_object(task, page) == 0);
    CHECK(whole_entry_and_port_lifetime(task, page) == 0);
    puts("memory entry share: data offsets, shared lifetime and protection masks verified");
    puts("memory entry share: XNU size, mask, error-order and port-only lifetime boundaries verified");
    return 0;
}
