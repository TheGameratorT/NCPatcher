#include "autoload_blocks.hpp"

#include <algorithm>
#include <sstream>

#include "../rom/layout.hpp"
#include "../system/except.hpp"
#include "../system/log.hpp"
#include "../utils/endian.hpp"
#include "../utils/util.hpp"

namespace ncp::patch::AutoloadBlocks {

namespace {

// The startup code sits at the start of the binary, and in every binary seen
// its CP15 setup is within the first few KiB.
constexpr std::size_t StartupScanSize = 0x4000;

// mcr p15, 0, rX, c9, c1, 0: write the DTCM region register. The register is
// bits 12-15.
constexpr u32 McrDtcmRegion = 0xEE090F11;
constexpr u32 McrRegisterMask = 0x0000F000;

// ldr rX, [pc, #+/-imm12]
constexpr u32 LdrPcMask = 0x0F7F0000;
constexpr u32 LdrPc = 0x051F0000;

// The low bits of the DTCM region register hold its size and are not part of
// the base, which is at least 4 KiB aligned.
constexpr u32 TcmRegionBaseMask = 0xFFFFF000;

bool inItcm(u32 address)
{
	return address < ItcmMirrorEnd;
}

u32 itcmEnd(u32 address)
{
	return (address & ~(ItcmSize - 1)) + ItcmSize;
}

bool inDtcm(u32 address, std::optional<u32> dtcmBase)
{
	return dtcmBase && address >= *dtcmBase && address < *dtcmBase + DtcmSize;
}

}

std::optional<u32> findDtcmBase(const ArmBin& arm)
{
	if (!arm.isArm9())
		return std::nullopt;

	const std::vector<u8>& data = arm.data();
	const std::size_t end = std::min(data.size(), StartupScanSize) & ~std::size_t(3);

	for (std::size_t off = 0; off < end; off += 4)
	{
		const u32 mcr = ncp::le::readU32(data, off);
		if ((mcr & ~McrRegisterMask) != McrDtcmRegion)
			continue;
		const u32 reg = (mcr & McrRegisterMask) >> 12;

		// The value is built in the register by an `ldr` from the literal
		// pool, then `orr`ed with the size bits. Look a few instructions back
		// for the `ldr` into the same register.
		for (std::size_t back = 1; back <= 4 && back * 4 <= off; back++)
		{
			const std::size_t ldrOff = off - back * 4;
			const u32 ldr = ncp::le::readU32(data, ldrOff);
			if ((ldr & LdrPcMask) != LdrPc || ((ldr >> 12) & 0xF) != reg)
				continue;

			const u32 imm = ldr & 0xFFF;
			const std::size_t pc = ldrOff + 8;
			const bool up = (ldr & 0x00800000) != 0;
			if (!up && imm > pc)
				break;
			const std::size_t literal = up ? pc + imm : pc - imm;
			if (literal + 4 > data.size())
				break;

			return ncp::le::readU32(data, literal) & TcmRegionBaseMask;
		}
	}

	return std::nullopt;
}

std::optional<u32> findMainStackLow(const ArmBin& arm)
{
	if (!arm.isArm9())
		return std::nullopt;

	// The two values the stack's top check marker takes, by build type.
	constexpr u32 StackTopMarkers[] = { 0x7BF9DD5B, 0xFBDD37BB };

	// Thread setup works out the stack's low end as
	//     lo = size <= 0 ? arenaLo - size : hiMax - size
	// which compiles to `ldr rS, =size`, `cmp rS, #0`, `ldrle rL, =arenaLo`,
	// `suble rD, rL, rS`. The marker store comes a few instructions later,
	// with the marker loaded from the same literal pool.
	constexpr u32 LdrLe = 0xD51F0000;
	constexpr u32 LdrAl = 0xE51F0000;
	constexpr u32 LdrCondMask = 0xFF7F0000;
	constexpr u32 SubLeReg = 0xD0400000;   // suble rd, rn, rm, no shift
	constexpr u32 SubRegMask = 0xFFE00FF0;
	constexpr std::size_t SearchBack = 64 * 4;

	const std::vector<u8>& data = arm.data();
	const std::size_t size = data.size() & ~std::size_t(3);

	// Code and its literal pool are in the same block of the binary, so
	// pc-relative loads resolve within the file the same as in RAM, wherever
	// the block is loaded.
	auto literalOf = [&](std::size_t off, u32 ldr) -> std::optional<std::size_t> {
		const u32 imm = ldr & 0xFFF;
		const std::size_t pc = off + 8;
		const std::size_t literal = (ldr & 0x00800000) ? pc + imm : pc - imm;
		if ((ldr & 0x00800000) == 0 && imm > pc)
			return std::nullopt;
		if (literal + 4 > size)
			return std::nullopt;
		return literal;
	};

	for (std::size_t off = 0; off + 4 <= size; off += 4)
	{
		const u32 ldr = ncp::le::readU32(data, off);
		if ((ldr & 0x0F7F0000) != 0x051F0000)
			continue;
		const std::optional<std::size_t> marker = literalOf(off, ldr);
		if (!marker)
			continue;
		const u32 value = ncp::le::readU32(data, *marker);
		if (value != StackTopMarkers[0] && value != StackTopMarkers[1])
			continue;

		const std::size_t from = off >= SearchBack ? off - SearchBack : 0;
		for (std::size_t sub = off; sub > from; sub -= 4)
		{
			const u32 subIns = ncp::le::readU32(data, sub - 4);
			if ((subIns & SubRegMask) != SubLeReg)
				continue;
			const std::size_t subOff = sub - 4;
			const u32 rn = (subIns >> 16) & 0xF;
			const u32 rm = subIns & 0xF;

			std::optional<u32> arenaLo;
			std::optional<s32> stackSize;
			for (std::size_t back = subOff; back > from && (!arenaLo || !stackSize); back -= 4)
			{
				const std::size_t at = back - 4;
				const u32 ins = ncp::le::readU32(data, at);
				const u32 rd = (ins >> 12) & 0xF;
				const bool isLdrLe = (ins & LdrCondMask) == LdrLe;
				const bool isLdrAl = (ins & LdrCondMask) == LdrAl;
				if (!arenaLo && isLdrLe && rd == rn)
				{
					if (const auto lit = literalOf(at, ins))
						arenaLo = ncp::le::readU32(data, *lit);
				}
				else if (!stackSize && isLdrAl && rd == rm)
				{
					if (const auto lit = literalOf(at, ins))
						stackSize = s32(ncp::le::readU32(data, *lit));
				}
			}

			if (!arenaLo || !stackSize)
				break;
			if (*stackSize > 0)
				return std::nullopt;
			return *arenaLo - u32(*stackSize);
		}
	}

	return std::nullopt;
}

Slot resolveSlot(const ArmBin& arm, Destination destination, bool append, u32 address,
                 std::optional<u32> dtcmBase)
{
	const std::vector<ArmBin::AutoLoadEntry>& list = arm.getAutoloadList();

	Slot slot;
	if (append)
	{
		std::optional<std::size_t> index;
		switch (destination.kind())
		{
		case Destination::Kind::Autoload:
			if (destination.index() < list.size())
				index = destination.index();
			break;
		case Destination::Kind::Itcm:
			for (std::size_t i = 0; i < list.size() && !index; i++)
			{
				if (inItcm(list[i].address))
					index = i;
			}
			break;
		case Destination::Kind::Dtcm:
			for (std::size_t i = 0; i < list.size() && !index && dtcmBase; i++)
			{
				if (list[i].address == *dtcmBase)
					index = i;
			}
			break;
		default:
			break;
		}

		if (!index)
		{
			std::ostringstream oss;
			oss << "Region " << OSTR(destination.name()) << " names an autoload block this "
			    << (arm.isArm9() ? "ARM9" : "ARM7") << " binary does not have.";
			if (destination.kind() == Destination::Kind::Autoload)
			{
				oss << OREASONNL "Its autoload list has " << list.size() << " entr"
				    << (list.size() == 1 ? "y" : "ies") << ", " << OSTRa("al0");
				if (list.size() > 1)
					oss << " to " << OSTRa("al" + std::to_string(list.size() - 1));
				oss << ". To add a new block, use " << OSTRa("mode: create") << " with an "
				    << OSTRa("address") << ".";
			}
			else if (destination.kind() == Destination::Kind::Itcm)
			{
				oss << OREASONNL "No entry of its autoload list loads below 0x02000000.";
			}
			else if (!dtcmBase)
			{
				oss << OREASONNL "NCPatcher could not find where its startup code sets the DTCM "
				    << "base, so it cannot tell which entry is DTCM. Name the entry by its "
				    << "index, as in " << OSTRa("al1") << ".";
			}
			else
			{
				oss << OREASONNL "Its DTCM is at " << OSTR(Util::intToAddr(int(*dtcmBase), 8))
				    << ", and no entry of its autoload list loads there.";
			}
			throw ncp::exception(oss.str());
		}

		const ArmBin::AutoLoadEntry& entry = list[*index];
		slot.entry = index;
		slot.address = ncp::rom::alignUp(entry.address + entry.size + entry.bssSize, u32(4));
	}
	else
	{
		slot.address = address;
	}

	if (inItcm(slot.address))
	{
		slot.limit = itcmEnd(slot.address);
		slot.area = "ITCM";
	}
	else if (inDtcm(slot.address, dtcmBase))
	{
		slot.limit = *dtcmBase + DtcmSize;
		slot.area = "DTCM";
	}
	else if (append && slot.entry && inDtcm(list[*slot.entry].address, dtcmBase))
	{
		// The entry fills DTCM to the brim, so the block would start past it.
		slot.limit = *dtcmBase + DtcmSize;
		slot.area = "DTCM";
	}

	return slot;
}

void appendBlock(ArmBin& arm, u32 address, const std::vector<u8>& payload, u32 bssSize)
{
	if (payload.size() % 4 != 0)
		throw ncp::exception("An autoload block must hold a whole number of words.");

	std::vector<u8>& data = arm.data();
	const u32 ramAddress = arm.getRamAddress();
	const u32 listStart = arm.autoloadListStart();
	const u32 listEnd = arm.autoloadListEnd();
	const std::size_t listStartOff = listStart - ramAddress;
	const std::size_t listEndOff = listEnd - ramAddress;
	const u32 size = u32(payload.size());

	// The entry goes in first, so that the payload, inserted before the list,
	// pushes it along with the rest of the list.
	std::vector<u8> entry(12);
	ncp::le::writeU32(entry, 0, address);
	ncp::le::writeU32(entry, 4, size);
	ncp::le::writeU32(entry, 8, bssSize);
	data.insert(data.begin() + std::ptrdiff_t(listEndOff), entry.begin(), entry.end());
	data.insert(data.begin() + std::ptrdiff_t(listStartOff), payload.begin(), payload.end());

	arm.setAutoloadListStart(listStart + size);
	arm.setAutoloadListEnd(listEnd + size + 12);
	arm.refreshAutoloadData();
}

}
