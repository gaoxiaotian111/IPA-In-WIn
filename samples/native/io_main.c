// Exercise the kernel device access port independently of UIKit and any GPU.
#include <mach/mach.h>
#include <mach/ndr.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <string.h>

static int request(mach_port_t port, int routine, void *message, size_t send_size, size_t capacity) {
    mach_msg_header_t *header = message;
    *header = (mach_msg_header_t){.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = send_size, .msgh_remote_port = port, .msgh_local_port = mig_get_reply_port(), .msgh_id = routine};
    return mach_msg(header, MACH_SEND_MSG | MACH_RCV_MSG, send_size, capacity, header->msgh_local_port,
                    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

int main(void) {
    union {
        mach_msg_header_t header;
        struct { mach_msg_header_t h; mach_msg_body_t body; mach_msg_port_descriptor_t port; } descriptor;
        unsigned char bytes[160];
    } message = {0};
    mach_port_t host = mach_host_self(), main_port = MACH_PORT_NULL;
    // mach_host.defs host_get_io_main replies with one coalescing send right.
    for (int i = 0; i < 2; ++i) {
        if (request(host, 205, &message, 24, sizeof message) || message.header.msgh_id != 305 ||
            !(message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || message.descriptor.body.msgh_descriptor_count != 1)
            return 1;
        mach_port_t right = message.descriptor.port.name;
        if (!MACH_PORT_VALID(right) || (i && main_port != right)) return 2;
        main_port = right;
    }
    if (mach_port_deallocate(mach_task_self(), main_port)) return 3;
    if (request(main_port, 2877, &message, 24, sizeof message) || message.header.msgh_size != 44 ||
        message.header.msgh_id != 2977) return 4;
    uint64_t version;
    memcpy(&version, message.bytes + 36, sizeof version);
    if (version != 20210810) return 5; // xnu device_types.h IOKIT_SERVER_VERSION
    const char *paths[] = {"IODeviceTree:/native-sample", "IOService:/IOResources/IndependentProbe",
                           "IOService:/IOResources/IOCoreSurfaceRoot", "IOService:/IOResources/IOCoreSurfaceRoot"};
    const uint32_t offset = 0;
    mach_port_t surface = MACH_PORT_NULL;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t count = (uint32_t)strlen(paths[i]) + 1;
        memcpy(message.bytes + 24, &NDR_record, 8);
        memcpy(message.bytes + 32, &offset, 4);
        memcpy(message.bytes + 36, &count, 4);
        memcpy(message.bytes + 40, paths[i], count);
        if (request(main_port, 2809, &message, 40 + ((count + 3) & ~3u), sizeof message) ||
            message.header.msgh_id != 2909 || message.header.msgh_size != 40 ||
            !(message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || message.descriptor.body.msgh_descriptor_count != 1)
            return 6;
        mach_port_t right = message.descriptor.port.name;
        if (i < 2 && right != MACH_PORT_NULL) return 21;
        if (i == 2) surface = right;
        if (i == 3 && (!MACH_PORT_VALID(surface) || right != surface ||
            mach_port_deallocate(mach_task_self(), surface) || mach_port_deallocate(mach_task_self(), surface))) return 22;
    }
    puts("IOResources: absent child null, surface child coalesced");
    const char plane[] = "IODeviceTree";
    const uint32_t plane_count = sizeof plane, padded = (plane_count + 3) & ~3u;
    for (uint32_t options = 0; options < 2; ++options) {
        memcpy(message.bytes + 24, &NDR_record, 8);
        memcpy(message.bytes + 32, &offset, 4);
        memcpy(message.bytes + 36, &plane_count, 4);
        memcpy(message.bytes + 40, plane, plane_count);
        memcpy(message.bytes + 40 + padded, &options, 4);
        if (request(main_port, 2806, &message, 44 + padded, sizeof message) ||
            message.header.msgh_id != 2906 || message.header.msgh_size != 36 ||
            (message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX)) return 19;
        uint32_t error;
        memcpy(&error, message.bytes + 32, 4);
        if (error != 0xe00002c2u) return 20;
    }
    puts("IODeviceTree iterator flat/recursive=e00002c2");
    // device.defs io_service_get_matching_service_bin. A private class name
    // cannot match a published service in this boot.
    const char key[] = "IOProviderClass", value[] = "IndependentProbe";
    uint32_t query[] = {0xd3, 0x81000001, 0x08000000 | sizeof key, 0,0,0,0,
                        0x89000000 | (sizeof value - 1), 0,0,0,0};
    memcpy(query + 3, key, sizeof key);
    memcpy(query + 8, value, sizeof value - 1);
    uint32_t bytes = sizeof query;
    memcpy(message.bytes + 24, &NDR_record, 8);
    memcpy(message.bytes + 32, &bytes, 4);
    memcpy(message.bytes + 36, query, bytes);
    if (request(main_port, 2880, &message, 36 + bytes, sizeof message) ||
        message.header.msgh_id != 2980 || message.header.msgh_size != 36 ||
        (message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX)) return 8;
    uint32_t code;
    memcpy(&code, message.bytes + 32, 4);
    if (code != 0xe00002f0) return 9;
    memcpy(message.bytes + 24, &NDR_record, 8);
    memcpy(message.bytes + 32, &bytes, 4);
    memcpy(message.bytes + 36, query, bytes);
    if (request(main_port, 2881, &message, 36+bytes, sizeof message) || message.header.msgh_id != 2981 ||
        message.header.msgh_size != 40 || message.descriptor.body.msgh_descriptor_count != 1) return 11;
    mach_port_t iterator = message.descriptor.port.name;
    if (!MACH_PORT_VALID(iterator)) return 12;
    for (int pass = 0; pass < 2; ++pass) {
        if (request(iterator, 2802, &message, 24, sizeof message) || message.header.msgh_size != 36) return 13;
        uint32_t next;
        memcpy(&next, message.bytes+32, 4);
        if (next != 0xe00002c0) return 14;
        if (request(iterator, 2803, &message, 24, sizeof message) || message.header.msgh_size != 36) return 15;
        memcpy(&next, message.bytes+32, 4);
        if (next) return 16;
    }
    if (mach_port_deallocate(mach_task_self(), iterator)) return 17;
    host_basic_info_data_t info;
    mach_msg_type_number_t info_count = HOST_BASIC_INFO_COUNT;
    int logical_max = 0;
    size_t length = sizeof logical_max;
    if (host_info(host, HOST_BASIC_INFO, (host_info_t)&info, &info_count) ||
        sysctlbyname("hw.logicalcpu_max", &logical_max, &length, NULL, 0) ||
        length != sizeof logical_max || logical_max < 1 || logical_max != info.logical_cpu_max) return 10;
    int physical_max = 0;
    length = sizeof physical_max;
    if (sysctlbyname("hw.physicalcpu_max", &physical_max, &length, NULL, 0) ||
        length != sizeof physical_max || physical_max < 1 || physical_max != info.physical_cpu_max) return 18;
    printf("class lookup %08x, logical CPUs %d\n", code, logical_max);
    if (mach_port_deallocate(mach_task_self(), main_port) || mach_port_deallocate(mach_task_self(), host)) return 7;
    printf("device port coalesced, version %llu, absent entry 0\n", (unsigned long long)version);
    return 0;
}
