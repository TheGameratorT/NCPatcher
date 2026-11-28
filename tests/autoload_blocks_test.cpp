#include "../source/ndsbin/armbin.hpp"
#include "../source/patch/autoload_blocks.hpp"
#include "../source/utils/endian.hpp"

#include <iostream>
#include <vector>

namespace {

namespace AB = ncp::patch::AutoloadBlocks;

constexpr u32 Ram = 0x02000000;
constexpr u32 Itcm = 0x01FF8000;
constexpr u32 Dtcm = 0x027E0000;

constexpr std::size_t ModuleParamsOffset = 0x40;
constexpr std::size_t StartupOffset = 0x80;
constexpr std::size_t AutoloadOffset = 0x100;
constexpr u32 ItcmData = 0x10;
constexpr u32 ItcmBss = 0x8;
constexpr u32 DtcmData = 0x8;
constexpr std::size_t AutoloadListOffset = AutoloadOffset + ItcmData + DtcmData;

constexpr u32 ItcmWord = 0x11111111;
constexpr u32 DtcmWord = 0x22222222;

// An ARM9 binary laid out the way retail games are: startup code that
// programs the DTCM base, then the autoload data, then the autoload list,
// which holds an ITCM entry and a DTCM entry.
ArmBin makeArm9(bool withDtcmSetup = true, std::optional<s32> stackSize = std::nullopt)
{
	using ncp::le::writeU32;
	using MP = ArmBin::ModuleParams;

	std::vector<u8> data(AutoloadListOffset + 2 * 12);
	writeU32(data, 0x1C, Ram + ModuleParamsOffset);

	const u32 listStart = Ram + AutoloadListOffset;
	const u32 autoloadStart = Ram + AutoloadOffset;
	writeU32(data, ModuleParamsOffset + MP::AutoloadListStart, listStart);
	writeU32(data, ModuleParamsOffset + MP::AutoloadListEnd, listStart + 2 * 12);
	writeU32(data, ModuleParamsOffset + MP::AutoloadStart, autoloadStart);
	writeU32(data, ModuleParamsOffset + MP::StaticBssStart, autoloadStart);
	writeU32(data, ModuleParamsOffset + MP::StaticBssEnd, autoloadStart);

	if (withDtcmSetup)
	{
		// ldr r0, [pc, #8]; orr r0, r0, #0xA; mcr p15, 0, r0, c9, c1, 0; nop; .word Dtcm
		const u32 code[] = { 0xE59F0008, 0xE380000A, 0xEE090F11, 0xE1A00000, Dtcm };
		for (std::size_t i = 0; i < std::size(code); i++)
			writeU32(data, StartupOffset + i * 4, code[i]);
	}

	if (stackSize)
	{
		// Thread setup: ldr r12, =size; cmp r12, #0; ldrle r0, =arenaLo;
		// suble r4, r0, r12; ldr r1, =marker; str r1, [r4]. The literals
		// follow at 0xC0.
		const u32 code[] = { 0xE59FC018, 0xE35C0000, 0xD59F0014, 0xD040400C, 0xE59F1010, 0xE5841000 };
		for (std::size_t i = 0; i < std::size(code); i++)
			writeU32(data, 0xA0 + i * 4, code[i]);
		writeU32(data, 0xC0, u32(*stackSize));
		writeU32(data, 0xC4, Dtcm + DtcmData);
		writeU32(data, 0xC8, 0x7BF9DD5B);
	}

	for (u32 i = 0; i < ItcmData; i += 4)
		writeU32(data, AutoloadOffset + i, ItcmWord);
	for (u32 i = 0; i < DtcmData; i += 4)
		writeU32(data, AutoloadOffset + ItcmData + i, DtcmWord);

	const u32 list[] = { Itcm, ItcmData, ItcmBss, Dtcm, DtcmData, 0 };
	for (std::size_t i = 0; i < std::size(list); i++)
		writeU32(data, AutoloadListOffset + i * 4, list[i]);

	ArmBin arm;
	arm.load(std::move(data), Ram, Ram, Ram + 0x20, true);
	return arm;
}

bool passed = true;

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::cout << "FAIL: " << message << '\n';
		passed = false;
	}
}

template<typename F>
bool throws(F&& f)
{
	try { f(); } catch (const std::exception&) { return true; }
	return false;
}

} // namespace

int main()
{
	{
		const ArmBin arm = makeArm9();
		check(AB::findDtcmBase(arm) == Dtcm, "the DTCM base is read from the CP15 setup");
		check(!AB::findDtcmBase(makeArm9(false)), "no CP15 setup, no DTCM base");
	}

	{
		check(AB::findMainStackLow(makeArm9(true, 0)) == Dtcm + DtcmData,
			"a stack size of zero takes all of DTCM after the game's data");
		check(AB::findMainStackLow(makeArm9(true, -0x100)) == Dtcm + DtcmData + 0x100,
			"a negative size leaves that many bytes below the stack");
		check(!AB::findMainStackLow(makeArm9(true, 0x800)), "a positive size sizes it from the top");
		check(!AB::findMainStackLow(makeArm9()), "no thread setup, no answer");
	}

	{
		const ArmBin arm = makeArm9();
		const std::optional<u32> dtcm = AB::findDtcmBase(arm);

		const AB::Slot itcm = AB::resolveSlot(arm, Destination::itcm(), true, 0, dtcm);
		check(itcm.address == Itcm + ItcmData + ItcmBss, "itcm appends after the entry's data and bss");
		check(itcm.limit == AB::ItcmMirrorEnd, "and may not pass the end of ITCM");
		check(itcm.entry == 0u && itcm.area == "ITCM", "itcm is the entry that loads into ITCM");

		const AB::Slot dtcmSlot = AB::resolveSlot(arm, Destination::dtcm(), true, 0, dtcm);
		check(dtcmSlot.address == Dtcm + DtcmData, "dtcm appends after the entry's data");
		check(dtcmSlot.limit == Dtcm + AB::DtcmSize, "and may not pass the end of DTCM");

		const AB::Slot al1 = AB::resolveSlot(arm, Destination::autoload(1), true, 0, dtcm);
		check(al1.address == dtcmSlot.address && al1.entry == 1u, "al1 is the same entry as dtcm here");

		check(throws([&] { (void)AB::resolveSlot(arm, Destination::autoload(2), true, 0, dtcm); }),
			"appending to an entry the list does not have is refused");
		check(throws([&] { (void)AB::resolveSlot(arm, Destination::dtcm(), true, 0, std::nullopt); }),
			"dtcm without a known DTCM base is refused");

		const AB::Slot created = AB::resolveSlot(arm, Destination::autoload(2), false, 0x02400000, dtcm);
		check(created.address == 0x02400000 && created.limit == 0 && !created.entry,
			"a created block outside the TCMs goes at its address with no limit");

		const AB::Slot inItcm = AB::resolveSlot(arm, Destination::autoload(2), false, 0x01FFF000, dtcm);
		check(inItcm.limit == AB::ItcmMirrorEnd && inItcm.area == "ITCM",
			"a created block in ITCM is held to it");
	}

	{
		ArmBin arm = makeArm9();
		const u32 itcmEnd = Itcm + ItcmData + ItcmBss;

		check(throws([&] { AB::appendBlock(arm, itcmEnd, std::vector<u8>(6), 0); }),
			"a payload that is not whole words is refused");

		std::vector<u8> first(8);
		ncp::le::writeU32(first, 0, 0xAAAA0001);
		ncp::le::writeU32(first, 4, 0xAAAA0002);
		AB::appendBlock(arm, itcmEnd, first, 4);

		std::vector<u8> second(4);
		ncp::le::writeU32(second, 0, 0xBBBB0001);
		AB::appendBlock(arm, 0x02400000, second, 0x20);

		const std::vector<ArmBin::AutoLoadEntry>& list = arm.getAutoloadList();
		check(list.size() == 4, "each block adds one entry");
		check(list[2].address == itcmEnd && list[2].size == 8 && list[2].bssSize == 4,
			"the first block's entry is at the end of the original list");
		check(list[3].address == 0x02400000 && list[3].size == 4 && list[3].bssSize == 0x20,
			"and the second after it");

		check(arm.read<u32>(Itcm) == ItcmWord, "the ITCM data is where it was");
		check(arm.read<u32>(Dtcm + 4) == DtcmWord, "the DTCM data is where it was");
		check(arm.read<u32>(itcmEnd) == 0xAAAA0001 && arm.read<u32>(itcmEnd + 4) == 0xAAAA0002,
			"the first block's payload reads back at its address");
		check(arm.read<u32>(0x02400000) == 0xBBBB0001, "the second block's payload reads back");

		check(arm.autoloadListStart() == Ram + AutoloadListOffset + 12,
			"the list moves past both payloads");
		check(arm.autoloadListEnd() == arm.autoloadListStart() + 4 * 12, "and holds four entries");
		check(arm.data().size() == AutoloadListOffset + 12 + 4 * 12,
			"the binary grows by the payloads and the entries");

		// What the startup code sees: the data runs from autoloadStart in list
		// order, a whole number of words per entry.
		ArmBin reloaded;
		reloaded.load(arm.data(), Ram, Ram, Ram + 0x20, true);
		check(reloaded.getAutoloadList().size() == 4 && reloaded.read<u32>(0x02400000) == 0xBBBB0001,
			"a binary loaded from the result reads the same");
	}

	if (passed)
		std::cout << "autoload_blocks_test: all checks passed\n";
	return passed ? 0 : 1;
}
