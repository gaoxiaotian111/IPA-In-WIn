#pragma once
#include <stdint.h>

// The host keeps items as opaque property lists, encrypted on disk. Matching
// and attribute rules are in Keychain.m.
enum IPAKeychainOp {
    IPAKeychainLoad = 124, // request address. Returns the size of all records; they are written when they fit.
    IPAKeychainCommit,     // changes address, size. All or none. Returns a row id (1 without an insertion), 0 for a duplicate, -1 for a storage failure.
};
typedef struct {
    uint64_t groups, groups_size; // access groups, each with a zero byte at the end
    uint64_t records, capacity;   // IPAKeychainRecord and item bytes, repeated
    char item_class[4];
    uint32_t reserved;
} IPAKeychainRequest;
typedef struct { int64_t id; uint64_t size; } IPAKeychainRecord;
typedef struct {
    int64_t id;       // 0 for a new item
    uint64_t size;    // property list bytes, 0 deletes the item
    uint8_t primary_key[32];
    char item_class[4];
    uint32_t group_size;
} IPAKeychainChange; // the group and the property list follow
