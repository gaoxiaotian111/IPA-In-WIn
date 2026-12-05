#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>
#include "../guest/shim/keychain_bridge.h"

// Keychain items of the virtual device: one database for all applications,
// apart from their data containers. The contents are encrypted with a key
// that only this Windows user can open (DPAPI).
namespace ipa {
class Cpu;
void keychain_call(Cpu& c, uint64_t op);
}
