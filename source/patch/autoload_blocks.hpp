#pragma once

#include <optional>
#include <string>
#include <vector>

#include "../config/destination.hpp"
#include "../ndsbin/armbin.hpp"
#include "../utils/types.hpp"

// Autoload blocks: the entries of a binary's autoload list, which the game's
// startup code walks before main(), copying each block's data to its address
// and zeroing the bss after it.
//
// A region whose dest is `alN`, `itcm` or `dtcm` gets a block of its own,
// added at the end of the list. In `append` mode the block goes right after
// the data and bss of the entry it names. In `create` mode it goes at the
// region's address.
namespace ncp::patch::AutoloadBlocks {

// ITCM sits at address 0 and repeats every 32 KiB up to main RAM. Games load
// it at the last repeat, 0x01FF8000.
constexpr u32 ItcmSize = 0x8000;
constexpr u32 ItcmMirrorEnd = 0x02000000;
constexpr u32 DtcmSize = 0x4000;

// Main RAM as a retail DS has it. The 12 MiB after it, up to 0x03000000,
// repeat these 4 MiB.
constexpr u32 MainRamStart = 0x02000000;
constexpr u32 MainRamSize = 0x00400000;
constexpr u32 MainRamMirrorEnd = 0x03000000;

// The DTCM base the startup code programs into CP15: the literal its `ldr`
// loads right before `mcr p15, 0, rX, c9, c1, 0`. Nothing when the startup
// code does not match. Only the ARM9 has DTCM.
[[nodiscard]] std::optional<u32> findDtcmBase(const ArmBin& arm);

// The main thread's stack lives in DTCM, above the game's own DTCM data. When
// the game sizes it from that end (a system stack size of zero or less), the
// stack reaches down to this address, and thread setup writes a check marker
// in its lowest word after the autoload blocks are copied. Nothing may load
// at or above it. Nothing is returned when the game sizes the stack from the
// top of DTCM instead, which leaves free space below the stack, or when its
// thread setup does not match.
[[nodiscard]] std::optional<u32> findMainStackLow(const ArmBin& arm);

// Where one region's block goes, worked out from the binary's own autoload
// list before anything is added to it.
struct Slot
{
	u32 address = 0;

	// The end address the block may not pass: the end of the ITCM or DTCM it
	// is in. Zero when it is in neither and only maxsize limits it.
	u32 limit = 0;

	// The original entry an appended block extends.
	std::optional<std::size_t> entry;

	// What the slot is in, for messages: "ITCM", "DTCM", or empty.
	std::string area;
};

// Works out the slot for `destination`, whose kind is Autoload, Itcm or Dtcm.
// `append` is false for a `create` region, whose address is `address`. Throws
// when the entry it names does not exist.
[[nodiscard]] Slot resolveSlot(const ArmBin& arm, Destination destination, bool append, u32 address,
                               std::optional<u32> dtcmBase);

// Adds a block at the end of the autoload list: `payload` is copied to
// `address` at boot and `bssSize` bytes after it are zeroed. The payload goes
// right after the data of the entries already there, which is right before the
// list, and the list moves past it. `payload` must be a whole number of words,
// because the startup code copies words.
void appendBlock(ArmBin& arm, u32 address, const std::vector<u8>& payload, u32 bssSize);

}
