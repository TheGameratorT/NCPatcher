#include "patch_maker.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <sstream>
#include <cstring>

#include "filesystem_manager.hpp"
#include "patch_tracker.hpp"
#include "library_manager.hpp"
#include "overwrite_region_manager.hpp"
#include "linker.hpp"
#include "dependency_resolver.hpp"
#include "asm_generator.hpp"
#include "arenalo_finder.hpp"
#include "patch_group.hpp"

#include "../system/diagnostics.hpp"
#include "../system/log.hpp"
#include "../system/except.hpp"
#include "../system/cache.hpp"
#include "../utils/util.hpp"
#include "../utils/endian.hpp"
#include "../ndsbin/icodebin.hpp"
#include "../rom/layout.hpp"

namespace ncp::patch {

/*
 * TODO: Endianness checks
 * */

constexpr std::size_t SizeOfHookBridge = 20;
constexpr std::size_t SizeOfArm2ThumbJumpBridge = 8;

PatchMaker::PatchMaker() = default;
PatchMaker::~PatchMaker() = default;

void PatchMaker::makeTarget(
	const BuildTarget& target,
	const ncp::Context& ctx,
	ncp::rom::RomAccessor& rom,
	core::CompilationUnitManager& compilationUnitMgr,
	std::vector<std::unique_ptr<core::CompilationUnitManager>>& runtimeUnitMgrs
	)
{
	// Store core data references
	m_target = &target;
	m_ctx = &ctx;
	m_paths = &ctx.paths;
	m_rom = &rom;
	m_compilationUnitMgr = &compilationUnitMgr;
	m_runtimeUnitMgrs = &runtimeUnitMgrs;

	// TODO: change this, the user might want to link only a library
	if (m_compilationUnitMgr->getUnits().empty())
		throw ncp::exception("There are no compilation units to link.");

	try {
		initializeComponents();
		setupFileSystem();
		prepareBuildEnvironment();
		generateElfFile();
		processPatches();
		makeRuntimeModules(runtimeUnitMgrs);
		finalizeBuild();
	}
	catch (const std::exception&) {
		// Cleanup on failure if needed
		throw;
	}

	const std::vector<u32>& patchedOverlays = m_ctx->rebuild->patchedOverlays(m_target->getArm9());
	const std::size_t regionCount = m_overwriteRegionManager->getOverwriteRegions().size();
	const OverwriteStats& stats = m_overwriteRegionManager->getStats();

	std::ostringstream oss;
	bool first = true;
	auto clause = [&](std::size_t count, const char* singular, const char* plural) {
		if (count == 0)
			return;
		oss << (first ? "" : ", ") << count << " " << (count == 1 ? singular : plural);
		first = false;
	};
	const auto& patchInfo = m_patchTracker->getPatchInfo();
	const std::size_t groupedCount = std::count_if(patchInfo.begin(), patchInfo.end(),
		[](const auto& info) { return !info->group.empty(); });
	clause(patchInfo.size() - groupedCount, "hook", "hooks");
	if (groupedCount != 0)
	{
		const std::size_t groupCount = layoutGroups(patchInfo).size();
		clause(groupedCount, "runtime patch", "runtime patches");
		oss << " in " << groupCount << (groupCount == 1 ? " group" : " groups");
	}
	clause(regionCount, "overwrite region", "overwrite regions");
	if (regionCount != 0)
	{
		oss << " (" << Util::humanSize(stats.usedBytes) << "/" << Util::humanSize(stats.capacityBytes) << " used";
		if (stats.spilledBytes != 0)
			oss << ", " << stats.spilledSections << " spilled to newcode";
		oss << ")";
	}
	clause(patchedOverlays.size(), "overlay", "overlays");
	if (first)
		oss << "nothing to patch";
	Log::step("Patching", oss.str());
}

void PatchMaker::initializeComponents()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchInit, m_target->getArm9() ?
		"Failed to initialize components for ARM9 target." :
		"Failed to initialize components for ARM7 target.");

	// Create component managers
	m_fileSystemManager = std::make_unique<FileSystemManager>();
	m_patchTracker = std::make_unique<PatchTracker>();
	m_libraryManager = std::make_unique<LibraryManager>();
	m_overwriteRegionManager = std::make_unique<OverwriteRegionManager>();
	m_linker = std::make_unique<Linker>();
	m_dependencyResolver = std::make_unique<DependencyResolver>();

	// Initialize all components
	m_fileSystemManager->initialize(*m_target, *m_ctx, *m_rom);
	m_dependencyResolver->initialize(*m_ctx, *m_compilationUnitMgr);
	m_patchTracker->initialize(*m_target, *m_ctx, *m_compilationUnitMgr, *m_dependencyResolver);
	m_libraryManager->initialize(*m_target, *m_ctx, *m_compilationUnitMgr);
	m_overwriteRegionManager->initialize(*m_ctx, *m_target);
	m_linker->initialize(*m_target, *m_ctx, *m_compilationUnitMgr, m_newcodeAddrForDest);
}

void PatchMaker::setupFileSystem()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchFileSystemSetup, m_target->getArm9() ?
		"Failed to setup filesystem for ARM9 target." :
		"Failed to setup filesystem for ARM7 target.");

	m_fileSystemManager->createBuildDirectory();
	m_fileSystemManager->createBackupDirectory();
}

void PatchMaker::prepareBuildEnvironment()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchEnvironment, m_target->getArm9() ?
		"Failed to prepare build environment for ARM9 target." :
		"Failed to prepare build environment for ARM7 target.");

	m_fileSystemManager->loadArmBin();
	m_fileSystemManager->loadOverlayTableBin();

	// Reload the overlays the previous build patched, so that any this build no
	// longer touches get restored from their backups.
	//
	// The list is a record of a previous run, not a fact about this ROM, and an
	// entry naming an overlay this processor does not have is therefore stale
	// rather than fatal: a build whose arm7 and arm9 lists were once written
	// to the wrong slots left exactly that behind, and indexing on it read off
	// the end of an empty overlay table.
	std::vector<u32>& patchedOverlays = m_ctx->rebuild->patchedOverlays(m_target->getArm9());
	const std::size_t overlayCount = m_fileSystemManager->getOvtEntries().size();

	std::size_t stale = 0;
	for (u32 ovID : patchedOverlays)
	{
		if (ovID >= overlayCount)
		{
			const BuildTarget::Region* region = m_target->getRegionByDestination(Destination::overlay(u32(ovID)));
			if (region != nullptr && region->mode == BuildTarget::Mode::Create)
				continue;
			stale++;
			continue;
		}
		m_fileSystemManager->loadOverlayBin(ovID);
	}

	if (stale != 0)
	{
		Log::out << OWARN << "Ignored " << stale << " previously patched overlay(s) that this "
		         << (m_target->getArm9() ? "ARM9" : "ARM7") << " overlay table does not have."
		         << std::endl;
		std::erase_if(patchedOverlays, [overlayCount](u32 ovID) { return ovID >= overlayCount; });
	}

	// Determine newcode addresses
	fetchNewcodeAddr();
}

void PatchMaker::generateElfFile()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchElfGeneration, m_target->getArm9() ?
		"Failed to generate ELF files for ARM9 target." :
		"Failed to generate ELF files for ARM7 target.");

	// Load the user object ELFs
	for (auto* unit : m_compilationUnitMgr->getUserUnits())
	{
		auto elf = ncp::cache::CacheManager::getInstance().getOrLoadElf(unit->getObjectPath());
        // Cache the ELF pointer in the unit for future use
        unit->setElf(elf);
	}
	
	// Generate library compilation units and merge them with user units
	m_libraryManager->analyzeLibraryDependencies();
	m_libraryManager->generateLibraryUnits();

	// Analyze all dependencies first (this collects symbols and sections)
	m_dependencyResolver->analyzeObjectFiles();

	// Analyze patches and sections to determine entry points
	m_patchTracker->collectPatchesFromUnits();
	m_patchTracker->checkForOverlappingPatches();

	if (m_target->hasOverwrites())
	{
		m_overwriteRegionManager->setupOverwriteRegions();
		m_overwriteRegionManager->checkForConflictsWithPatches(m_patchTracker->getPatchInfo());
	}

	std::vector<std::string> externSymbols = m_patchTracker->getExternSymbols();
	for (std::string& symbol : collectRuntimeImports())
	{
		if (std::find(externSymbols.begin(), externSymbols.end(), symbol) == externSymbols.end())
			externSymbols.push_back(std::move(symbol));
	}

	// Get candidate sections for overwrites
	auto& candidateSections = m_patchTracker->getOverwriteCandidateSections();

	if (m_target->hasOverwrites())
	{
		// Measure the real, post-link size of every candidate with a
		// throwaway link, instead of predicting what the final link will
		// do. GC survival, section merging and per-section alignment are
		// all the real linker's decisions, not something worth
		// re-implementing.
		m_linker->createMeasurementScript(
			m_patchTracker->getPatchInfo(),
			externSymbols,
			m_overwriteRegionManager->getOverwriteRegions(),
			candidateSections
		);
		m_linker->linkMeasurementElf();
		std::vector<u32> measuredSizes = m_linker->readMeasuredSizes(candidateSections.size());

		// Assign sections to overwrite regions using their measured sizes
		m_overwriteRegionManager->assignMeasuredSections(candidateSections, measuredSizes);
	}

	// Generate the final ELF with properly filtered sections
	m_linker->createLinkerScript(
		m_patchTracker->getPatchInfo(),
		externSymbols,
		m_overwriteRegionManager->getOverwriteRegions()
	);
	m_linker->linkElfFile();
}

void PatchMaker::processPatches()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchProcessing, m_target->getArm9() ?
		"Failed to process patches for ARM9 target." :
		"Failed to process patches for ARM7 target.");

	// Analyze the ELF and apply patches
	m_linker->loadElfFile();

	const Elf32& elf = *m_linker->getElf();
	
	m_patchTracker->finalizePatchesWithElfData(elf);
	m_overwriteRegionManager->finalizeOverwritesWithElfData(elf);
	
	// Create operation context for improved parameter passing
	PatchOperationContext context(
		elf,
		m_patchTracker->getPatchInfo(),
		m_patchTracker->getNewcodeInfoForDest(),
		m_patchTracker->getAutogenDataInfoForDest(),
		m_newcodeAddrForDest,
		elf.getSectionHeaderTable()
	);
	
	applyPatchesToRom(context);
	m_linker->unloadElfFile();

	logLinkingSummary();
}

// The final ELF is only fully known once processPatches() has read it back
// (generateElfFile() only links it), so this runs after, not as part of
// generating the ELF, or every build would report "no new code".
void PatchMaker::logLinkingSummary()
{
	const auto& newcodeInfoForDest = m_patchTracker->getNewcodeInfoForDest();

	std::ostringstream oss;
	std::size_t overlayDests = 0;
	bool wroteMain = false;

	if (const auto it = newcodeInfoForDest.find(Destination::main()); it != newcodeInfoForDest.end())
	{
		const auto addr = m_newcodeAddrForDest.find(Destination::main());
		oss << "newcode ";
		if (addr != m_newcodeAddrForDest.end())
			oss << "0x" << std::hex << std::uppercase << addr->second << std::dec << ", ";
		oss << Util::humanSize(it->second->binSize) << " code";
		if (it->second->bssSize != 0)
			oss << " + " << Util::humanSize(it->second->bssSize) << " bss";
		wroteMain = true;
	}

	std::size_t autoloadDests = 0;
	for (const auto& [dest, info] : newcodeInfoForDest)
	{
		if (dest.isOverlay())
			overlayDests++;
		else if (dest.isAutoload())
			autoloadDests++;
	}
	if (overlayDests != 0)
	{
		oss << (wroteMain ? ", " : "");
		oss << overlayDests << " overlay newcode region" << (overlayDests == 1 ? "" : "s");
		wroteMain = true;
	}
	if (autoloadDests != 0)
	{
		oss << (wroteMain ? ", " : "");
		oss << autoloadDests << " autoload block" << (autoloadDests == 1 ? "" : "s");
		wroteMain = true;
	}

	if (!wroteMain)
		oss << "no new code";

	Log::step("Linking", oss.str());
}

void PatchMaker::finalizeBuild()
{
	ncp::ScopedContext ctx(ncp::Diag::PatchFinalize, m_target->getArm9() ?
		"Failed to finalize build for ARM9 target." :
		"Failed to finalize build for ARM7 target.");

	// Update patched overlays list
	std::vector<u32>& patchedOverlays = m_ctx->rebuild->patchedOverlays(m_target->getArm9());

	patchedOverlays.clear();
	for (const auto& [id, ov] : m_fileSystemManager->getLoadedOverlays())
	{
		if (ov->getDirty())
			patchedOverlays.push_back(id);
	}

	// Save all modified files
	m_fileSystemManager->saveOverlayBins();
	m_fileSystemManager->saveOverlayTableBin();
	m_fileSystemManager->saveArmBin();
}

void PatchMaker::fetchNewcodeAddr()
{
	ArmBin* arm = getArm();
	m_arenalo = m_target->arenaLo;

	auto newcodeAddrFromMissingArenaLo = [&](){
		ArenaLoFinder::findArenaLo(arm, m_arenalo, m_newcodeAddrForDest[Destination::main()]);
		Log::FileOnly fileOnly;
		Log::out << OINFO << "Found ArenaLo at: 0x" << std::uppercase << std::hex << m_arenalo << std::endl;
	};

	if (m_arenalo == 0)
	{
		{
			Log::FileOnly fileOnly;
			Log::out << OINFO << OSTR("arenaLo") << " not specified, searching..." << std::endl;
		}
		newcodeAddrFromMissingArenaLo();
	}
	else
	{
		if (m_target->getArm9())
		{
			u32 addr = arm->read<u32>(m_arenalo);
			if (arm->sanityCheckAddress(addr))
			{
				m_newcodeAddrForDest[Destination::main()] = addr;
			}
			else
			{
				Log::out << OWARN << "Invalid " << OSTR("arenaLo") << " provided, searching..." << std::endl;
				newcodeAddrFromMissingArenaLo();
			}
		}
		else
		{
			// ARM7 sanity check address not yet supported
			m_newcodeAddrForDest[Destination::main()] = arm->read<u32>(m_arenalo);
		}
	}
	
	auto& ovtEntries = m_fileSystemManager->getOvtEntries();
	for (auto& region : m_target->regions)
	{
		const Destination dest = region.destination;
		if (dest.isOverlay())
		{
			u32 addr;
			switch (region.mode)
			{
			case BuildTarget::Mode::Append:
			{
				auto& ovtEntry = ovtEntries[dest.index()];
				addr = ovtEntry.ramAddress + ovtEntry.ramSize + ovtEntry.bssSize;
				break;
			}
			case BuildTarget::Mode::Replace:
			{
				addr = (region.address == 0xFFFFFFFF) ? ovtEntries[dest.index()].ramAddress : region.address;
				break;
			}
			case BuildTarget::Mode::Create:
			{
				addr = region.address;
				break;
			}
			}
			m_newcodeAddrForDest[dest] = addr;
		}
	}

	planAutoloadBlocks();
}

void PatchMaker::planAutoloadBlocks()
{
	namespace AB = AutoloadBlocks;

	ArmBin* arm = getArm();
	m_autoloadSlots.clear();
	m_placedBlocks.clear();
	m_originalAutoloads = arm->getAutoloadList();

	std::vector<const BuildTarget::Region*> regions;
	for (const BuildTarget::Region& region : m_target->regions)
	{
		if (region.destination.isAutoload())
			regions.push_back(&region);
	}
	if (regions.empty())
		return;

	const std::optional<u32> dtcmBase = AB::findDtcmBase(*arm);
	if (dtcmBase)
	{
		Log::FileOnly fileOnly;
		Log::out << OINFO << "Found DTCM at: 0x" << std::uppercase << std::hex << *dtcmBase
		         << std::dec << std::endl;
	}

	m_mainStackLow = AB::findMainStackLow(*arm);
	if (m_mainStackLow)
	{
		Log::FileOnly fileOnly;
		Log::out << OINFO << "Found the main stack's low end at: 0x" << std::uppercase << std::hex
		         << *m_mainStackLow << std::dec << std::endl;
	}

	const u32 arenaLo = m_newcodeAddrForDest[Destination::main()];
	const bool arenaInMainRam = arenaLo >= AB::MainRamStart && arenaLo < AB::MainRamStart + AB::MainRamSize;

	std::map<std::size_t, Destination> extended;
	std::vector<u32> created;

	for (const BuildTarget::Region* region : regions)
	{
		const Destination dest = region->destination;
		const bool append = region->mode == BuildTarget::Mode::Append;
		const AB::Slot slot = AB::resolveSlot(*arm, dest, append, region->address, dtcmBase);

		if (slot.entry)
		{
			const auto [it, inserted] = extended.emplace(*slot.entry, dest);
			if (!inserted)
			{
				std::ostringstream oss;
				oss << "Regions " << OSTR(it->second.name()) << " and " << OSTR(dest.name())
				    << " both extend autoload entry " << OSTR("al" + std::to_string(*slot.entry)) << "."
				    << OREASONNL "Put their code in one of them.";
				throw ncp::exception(oss.str());
			}
		}
		else
		{
			created.push_back(dest.index());
		}

		// A retail DS has 4 MiB of main RAM, and the 12 MiB after it repeat
		// those 4 MiB. Where a block lands on a retail console is the address
		// it repeats.
		const bool inMainRam = slot.area.empty()
			&& slot.address >= AB::MainRamStart && slot.address < AB::MainRamMirrorEnd;
		if (inMainRam && arenaInMainRam)
		{
			const u32 retail = AB::MainRamStart | (slot.address & (AB::MainRamSize - 1));
			const bool mirrored = retail != slot.address;

			std::ostringstream oss;
			oss << OWARN << "Autoload block " << OSTR(dest.name()) << " loads at "
			    << OSTR(Util::intToAddr(int(slot.address), 8));
			if (mirrored)
			{
				oss << ", past the 4 MiB of main RAM a retail DS has." << OREASONNL
				    << "There it is a mirror of " << OSTR(Util::intToAddr(int(retail), 8));
				if (retail < arenaLo)
					oss << ", which is inside the game's own code and data";
				else
					oss << ", which is in the heap";
				oss << ". It only works on hardware with more RAM, such as a debug unit.";
			}
			else if (retail >= arenaLo)
			{
				oss << ", above ArenaLo (" << OSTR(Util::intToAddr(int(arenaLo), 8)) << ")."
				    << OREASONNL "That memory is the game's heap, and NCPatcher only moves ArenaLo "
				    << "for the main region, so the game may hand it out and overwrite the block.";
			}
			if (mirrored || retail >= arenaLo)
				Log::out << oss.str() << std::endl;
		}

		// Known to fail before linking: any code at all reaches the stack.
		if (slot.area == "DTCM")
			checkMainStack(dest, slot.address, slot.address + 1);

		m_autoloadSlots[dest] = slot;
		m_newcodeAddrForDest[dest] = slot.address;
	}

	// New blocks are named by the index they take, like created overlays,
	// so they must follow on from the list the binary has.
	std::sort(created.begin(), created.end());
	for (std::size_t i = 0; i < created.size(); i++)
	{
		const std::size_t expected = m_originalAutoloads.size() + i;
		if (created[i] != expected)
		{
			std::ostringstream oss;
			oss << "Cannot create autoload block " << OSTR("al" + std::to_string(created[i]))
			    << ": the next index is " << OSTR("al" + std::to_string(expected)) << "."
			    << OREASONNL "This " << (arm->isArm9() ? "ARM9" : "ARM7") << " binary's autoload list has "
			    << m_originalAutoloads.size() << " entries, and new blocks take the indices after them, in order.";
			throw ncp::exception(oss.str());
		}
	}
}

void PatchMaker::applyPatchesToRom(const PatchOperationContext& context)
{
	ncp::ScopedContext ctx(ncp::Diag::PatchApplication, m_target->getArm9() ?
		"Failed to apply patches for ARM9 target." :
		"Failed to apply patches for ARM7 target.");

	applyEachPatch(context);

	writeGroupTables(context);

	// Apply overwrite regions and newcode
	applyOverwriteRegions(context);
	applyNewcodeToDestinations(context);
}

void PatchMaker::applyEachPatch(const PatchOperationContext& context)
{
	for (const auto& patch : *context.patchInfo)
	{
		switch (patch->type)
		{
		case PatchType::Jump:
			applyJumpPatch(patch, context);
			break;
		case PatchType::Call:
			applyCallPatch(patch, context);
			break;
		case PatchType::Hook:
			applyHookPatch(patch, context);
			break;
		case PatchType::Over:
			applyOverPatch(patch, context);
			break;
		default:
			throw ncp::exception("Unsupported patch type for symbol: " + patch->symbol);
		}
	}
}

void PatchMaker::applyJumpPatch(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	if (!patch->destThumb && !patch->srcThumb) 
	{
		// ARM -> ARM
		writePatchOpCode(patch, RuntimeKind::ArmB, patch->srcAddress, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeB, patch->destAddress, patch->srcAddress);
			});
		});
	}
	else if (!patch->destThumb && patch->srcThumb) 
	{
		// ARM -> THUMB: Create bridge
		u32 bridgeAddr = createArm2ThumbJumpBridge(patch, context);
		writePatchOpCode(patch, RuntimeKind::ArmB, bridgeAddr, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeB, patch->destAddress, bridgeAddr);
			});
		});
	}
	else
	{
		// THUMB -> ARM or THUMB -> THUMB
		bool exchange = !patch->srcThumb;
		RuntimeKind kind = exchange ? RuntimeKind::ThumbJumpX : RuntimeKind::ThumbJump;
		u32 value = patch->srcAddress | (patch->srcThumb ? 1 : 0);
		if (m_runtimeModule != nullptr)
		{
			m_groupEntries[patch.get()] = { kind, value };
			return;
		}

		u8 patchData[8];
		le::writeU16(patchData, 0, AsmGenerator::thumbOpCodePushLR);
		le::writeU32(patchData, 2, callAsmGeneratorWithContext(patch, [&]() {
			return AsmGenerator::makeThumbCallOpCode(exchange, patch->destAddress + 2, patch->srcAddress);
		}));
		le::writeU16(patchData, 6, AsmGenerator::thumbOpCodePopPC);
		writePatch(patch, kind, value, patchData, 8);
	}
}

void PatchMaker::applyCallPatch(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	validateThumbInterworking(patch);
	
	if (!patch->destThumb && !patch->srcThumb) 
	{
		// ARM -> ARM
		writePatchOpCode(patch, RuntimeKind::ArmBL, patch->srcAddress, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeBL, patch->destAddress, patch->srcAddress);
			});
		});
	}
	else if (!patch->destThumb && patch->srcThumb) 
	{
		// ARM -> THUMB
		writePatchOpCode(patch, RuntimeKind::ArmBLX, patch->srcAddress | 1, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeBLXOpCode(patch->destAddress, patch->srcAddress);
			});
		});
	}
	else if (patch->destThumb && !patch->srcThumb) 
	{
		// THUMB -> ARM
		writePatchOpCode(patch, RuntimeKind::ThumbBLX, patch->srcAddress, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeThumbCallOpCode(true, patch->destAddress, patch->srcAddress);
			});
		});
	}
	else 
	{
		// THUMB -> THUMB
		writePatchOpCode(patch, RuntimeKind::ThumbBL, patch->srcAddress | 1, [&]() {
			return callAsmGeneratorWithContext(patch, [&]() {
				return AsmGenerator::makeThumbCallOpCode(false, patch->destAddress, patch->srcAddress);
			});
		});
	}
}

void PatchMaker::applyHookPatch(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	if (patch->destThumb)
	{
		std::ostringstream oss;
		oss << "Injecting hook from " << (patch->destThumb ? "THUMB" : "ARM") << " to "
			<< (patch->srcThumb ? "THUMB" : "ARM") << " is not supported, at ";
		oss << OSTRa(patch->getPrettyName()) << " (" << OSTR(patch->unit->getSourcePath().string()) << ")";
		throw ncp::exception(oss.str());
	}

	u32 hookBridgeAddr = createHookBridge(patch, context);
	writePatchOpCode(patch, RuntimeKind::ArmB, hookBridgeAddr, [&]() {
		return callAsmGeneratorWithContext(patch, [&]() {
			return AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeB, patch->destAddress, hookBridgeAddr);
		});
	});
}

void PatchMaker::applyOverPatch(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	if (!patch->group.empty() || m_runtimeModule != nullptr)
	{
		// The payload was linked into the main binary, or into the runtime
		// module, at srcAddress.
		m_groupEntries[patch.get()] = { RuntimeKind::Copy, patch->srcAddress };
		return;
	}

	ICodeBin* bin = getBinaryForDestination(patch->destAddressOv);
	const char* sectionData = context.elf->getSection<char>(static_cast<const Elf32_Shdr*>(context.sectionHeaderTable)[patch->sectionIdx]);
	bin->writeBytes(patch->destAddress, sectionData, patch->sectionSize);
}

u32 PatchMaker::createArm2ThumbJumpBridge(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	/*
	 * ARM to THUMB jump bridge:
	 * arm2thumb_jump_bridge:
	 *     LDR   PC, [PC,#-4]
	 *     .int: srcAddr+1
	 */
	
	auto infoIt = context.autogenDataInfoForDest->find(patch->srcDestination);
	if (infoIt == context.autogenDataInfoForDest->end())
		throw ncp::exception("Unexpected patch->srcDestination for autogenDataInfoForDest encountered.");

	auto& info = infoIt->second;
	std::vector<u8>& bridgeData = info->data;
	std::size_t offset = bridgeData.size();
	bridgeData.resize(offset + SizeOfArm2ThumbJumpBridge);

	u32 bridgeAddr = info->curAddress;

	if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
	{
		Log::out << "ARM->THUMB BRIDGE: " << Util::intToAddr(bridgeAddr, 8) 
		         << " for " << patch->getPrettyName()
		         << " from " << patch->unit->getObjectPath().filename().string() << std::endl;
	}

	const std::span<u8> bridgeWords(bridgeData.data() + offset, SizeOfArm2ThumbJumpBridge);

	le::writeU32(bridgeWords, 0, 0xE51FF004);                  // LDR PC, [PC,#-4]
	le::writeU32(bridgeWords, 4, patch->srcAddress | 1);       // int value to jump to

	if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
		Util::printDataAsHex(bridgeData.data() + offset, SizeOfArm2ThumbJumpBridge, 32);

	info->curAddress += SizeOfArm2ThumbJumpBridge;
	return bridgeAddr;
}

u32 PatchMaker::createHookBridge(const std::unique_ptr<PatchInfo>& patch, const PatchOperationContext& context)
{
	/*
	 * Hook bridge:
	 * hook_bridge:
	 *     PUSH {R0-R3,R12}
	 *     BL   srcAddr        @ BLX if srcAddr is THUMB
	 *     POP  {R0-R3,R12}
	 *     <unpatched destAddr's instruction>
	 *     B    (destAddr + 4)
	 */

	u32 ogOpCode = m_fileSystemManager->peekBinary(patch->destAddressOv)->read<u32>(patch->destAddress);

	auto infoIt = context.autogenDataInfoForDest->find(patch->srcDestination);
	if (infoIt == context.autogenDataInfoForDest->end())
		throw ncp::exception("Unexpected patch->srcDestination for autogenDataInfoForDest encountered.");

	auto& info = infoIt->second;
	std::vector<u8>& hookData = info->data;
	std::size_t offset = hookData.size();
	u32 hookBridgeAddr = info->curAddress;

	if (m_runtimeModule != nullptr)
	{
		hookData.resize(offset + AsmGenerator::SizeOfModuleHookBridge);
		callAsmGeneratorWithContext(patch, [&]() {
			AsmGenerator::makeModuleHookBridge(hookData.data() + offset, hookBridgeAddr,
				patch->srcAddress, patch->srcThumb, ogOpCode, patch->destAddress, m_target->getArm9());
		});

		if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
		{
			Log::out << "HOOK BRIDGE: " << Util::intToAddr(hookBridgeAddr, 8)
			         << " for " << patch->getPrettyName()
			         << " from " << patch->unit->getObjectPath().filename().string() << std::endl;
			Util::printDataAsHex(hookData.data() + offset, AsmGenerator::SizeOfModuleHookBridge, 32);
		}

		info->curAddress += AsmGenerator::SizeOfModuleHookBridge;
		return hookBridgeAddr;
	}

	hookData.resize(offset + SizeOfHookBridge);

	if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
	{
		Log::out << "HOOK BRIDGE: " << Util::intToAddr(hookBridgeAddr, 8) 
		         << " for " << patch->getPrettyName()
		         << " from " << patch->unit->getObjectPath().filename().string() << std::endl;
	}

	const std::span<u8> hookWords(hookData.data() + offset, SizeOfHookBridge);

	u32 jmpOpCode = callAsmGeneratorWithContext(patch, [&]() {
		return patch->srcThumb ? 
			AsmGenerator::makeBLXOpCode(hookBridgeAddr + 4, patch->srcAddress) : 
			AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeBL, hookBridgeAddr + 4, patch->srcAddress);
	});

	le::writeU32(hookWords, 0, AsmGenerator::armHookPush);
	le::writeU32(hookWords, 4, jmpOpCode);
	le::writeU32(hookWords, 8, AsmGenerator::armHookPop);
	le::writeU32(hookWords, 12, callAsmGeneratorWithContext(patch, [&]() {
		return AsmGenerator::fixupOpCode(ogOpCode, patch->destAddress, hookBridgeAddr + 12, m_target->getArm9());
	}));
	le::writeU32(hookWords, 16, callAsmGeneratorWithContext(patch, [&]() {
		return AsmGenerator::makeJumpOpCode(AsmGenerator::armOpcodeB, hookBridgeAddr + 16, patch->destAddress + 4);
	}));

	if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
		Util::printDataAsHex(hookData.data() + offset, SizeOfHookBridge, 32);

	info->curAddress += SizeOfHookBridge;
	return hookBridgeAddr;
}

void PatchMaker::writePatch(const std::unique_ptr<PatchInfo>& patch, RuntimeKind kind, u32 value, const u8* data, u32 size)
{
	if (!patch->group.empty())
	{
		m_groupEntries[patch.get()] = { kind, value };
		return;
	}

	ICodeBin* bin = getBinaryForDestination(patch->destAddressOv);
	bin->writeBytes(patch->destAddress, data, size);
}

void PatchMaker::writePatchOpCode(const std::unique_ptr<PatchInfo>& patch, RuntimeKind kind, u32 value, const std::function<u32()>& makeOpCode)
{
	if (m_runtimeModule != nullptr)
	{
		m_groupEntries[patch.get()] = { kind, value };
		return;
	}

	u8 data[4];
	le::writeU32(data, 0, makeOpCode());
	writePatch(patch, kind, value, data, 4);
}

void PatchMaker::writeGroupTables(const PatchOperationContext& context)
{
	std::vector<GroupLayout> groups = layoutGroups(*context.patchInfo);
	if (groups.empty())
		return;

	std::unordered_map<std::string, u32> addressForSymbol;
	Elf32::forEachSymbol(*context.elf, context.elf->getHeader(), context.elf->getSectionHeaderTable(),
	[&](const Elf32_Sym& symbol, std::string_view symbolName) -> bool {
		if (symbolName.starts_with("ncprt_group_"))
			addressForSymbol.emplace(symbolName, symbol.st_value);
		return false;
	});

	auto infoIt = context.autogenDataInfoForDest->find(Destination::main());
	if (infoIt == context.autogenDataInfoForDest->end())
		throw ncp::exception("The main region has no autogenerated data to hold the patch group tables.");
	AutogenDataInfo& info = *infoIt->second;

	for (const GroupLayout& group : groups)
	{
		auto addrIt = addressForSymbol.find(group.symbol());
		if (addrIt == addressForSymbol.end())
			throw ncp::exception("The table of patch group " + group.name + " was not linked.");
		u32 groupAddr = addrIt->second;

		std::size_t offset = groupAddr - info.address;
		if (info.data.size() < offset + group.size)
			info.data.resize(offset + group.size);
		const std::span<u8> block(info.data.data() + offset, group.size);

		if (group.patches.size() > 0xFFFF)
			throw ncp::exception("Patch group " + group.name + " has more than 65535 patches.");

		le::writeU32(block, 0, groupAddr + SizeOfGroupHeader);
		le::writeU16(block, 4, u16(group.patches.size()));
		block[6] = 0; // applied
		block[7] = 0; // flags
		writeGroupEntries(block.subspan(SizeOfGroupHeader), groupAddr + SizeOfGroupHeader, group.patches);

		if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
		{
			Log::out << "PATCH GROUP: " << Util::intToAddr(groupAddr, 8) << " " << group.name
			         << " (" << group.patches.size() << " patches)" << std::endl;
			Util::printDataAsHex(block.data(), group.size, 32);
		}
	}
}

void PatchMaker::writeGroupEntries(std::span<u8> block, u32 entriesAddr, const std::vector<const PatchInfo*>& patches) const
{
	u32 saveAddr = entriesAddr + u32(patches.size()) * SizeOfGroupEntry;

	std::size_t entryOffset = 0;
	for (const PatchInfo* patch : patches)
	{
		const GroupEntry& entry = m_groupEntries.at(patch);
		u32 size = patch->getOverwriteAmount();
		if (size > 0xFFFF)
		{
			std::ostringstream oss;
			oss << OSTRa(patch->getPrettyName()) << " (" << OSTR(patch->unit->getSourcePath().string())
			    << ") writes " << size << " bytes, more than a runtime patch can hold (65535).";
			throw ncp::exception(oss.str());
		}

		le::writeU32(block, entryOffset, patch->destAddress);
		le::writeU16(block, entryOffset + 4, u16(size));
		block[entryOffset + 6] = u8(entry.kind);
		block[entryOffset + 7] = 0; // flags
		le::writeU32(block, entryOffset + 8, entry.value);
		le::writeU32(block, entryOffset + 12, saveAddr);

		entryOffset += SizeOfGroupEntry;
		saveAddr += size;
	}
}

void PatchMaker::applyOverwriteRegions(const PatchOperationContext& context)
{
	for (const auto& overwrite : m_overwriteRegionManager->getOverwriteRegions())
	{
		if (overwrite->assignedSections.empty())
			continue;

		const Elf32_Shdr& sectionHeader = static_cast<const Elf32_Shdr*>(context.sectionHeaderTable)[overwrite->sectionIdx];

		ICodeBin* bin = getBinaryForDestination(binaryOfDestination(overwrite->destination));

		if (sectionHeader.sh_type == SHT_NOBITS)
		{
			// A region that ends up holding only bss comes out as SHT_NOBITS,
			// with no bytes in the ELF file at all. Its ROM bytes are
			// supposed to be zero (that is what makes arm bss safe to place
			// here in the first place), so write zeros directly instead of
			// reading from the ELF.
			std::vector<u8> zeros(overwrite->sectionSize, 0);
			bin->writeBytes(overwrite->startAddress, zeros.data(), overwrite->sectionSize);
		}
		else
		{
			const char* sectionData = context.elf->getSection<char>(sectionHeader);
			bin->writeBytes(overwrite->startAddress, sectionData, overwrite->sectionSize);
		}

		if (m_ctx->isVerbose(ncp::VerboseTag::Patch))
		{
			Log::out << OINFO << "Applied overwrite region " << OSTR(overwrite->name) 
				<< " at 0x" << std::hex << std::uppercase << overwrite->startAddress
				<< " (size: " << std::dec << overwrite->sectionSize << " bytes)" << std::endl;
		}
		
		// Mark as dirty if it's an overlay
		if (overwrite->destination.isOverlay())
		{
			static_cast<OverlayBin*>(bin)->setDirty(true);
		}
	}
}

void PatchMaker::applyNewcodeToDestinations(const PatchOperationContext& context)
{
	std::vector<Destination> destinations;
	destinations.reserve(context.newcodeInfoForDest->size());
	for (const auto& [dest, newcodeInfo] : *context.newcodeInfoForDest)
		destinations.push_back(dest);
	std::sort(destinations.begin(), destinations.end());

	// Main first, then the overlays, then the autoload blocks, which are
	// checked against where the overlays ended up.
	for (Destination dest : destinations)
	{
		const std::unique_ptr<NewcodeInfo>& newcodeInfo = context.newcodeInfoForDest->at(dest);
		if (dest.isMain())
			applyNewcodeToMainArm(dest, newcodeInfo, context);
		else if (dest.isAutoload())
			applyNewcodeToAutoload(dest, newcodeInfo, context);
		else
			applyNewcodeToOverlay(dest, newcodeInfo, context);
	}

	// The startup code reads each block's data out of the binary as loaded,
	// and the new blocks are copied last, so one that loads over the binary
	// would overwrite data still to be copied.
	const ArmBin* arm = getArm();
	const u32 imageStart = arm->getRamAddress();
	const u32 imageEnd = imageStart + u32(arm->data().size());
	for (const PlacedBlock& block : m_placedBlocks)
	{
		if (block.name != "main" && Util::overlaps(block.start, block.end, imageStart, imageEnd))
		{
			std::ostringstream oss;
			oss << "Autoload block " << OSTR(block.name) << " at "
			    << OSTR(Util::intToAddr(int(block.start), 8)) << " overlaps the "
			    << (arm->isArm9() ? "ARM9" : "ARM7") << " binary, which is loaded at "
			    << OSTR(Util::intToAddr(int(imageStart), 8)) << " to "
			    << OSTR(Util::intToAddr(int(imageEnd), 8)) << ".";
			throw ncp::exception(oss.str());
		}
	}
}

void PatchMaker::applyNewcodeToAutoload(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo, const PatchOperationContext& context)
{
	if (newcodeInfo->binSize + newcodeInfo->bssSize == 0)
		return;

	const BuildTarget::Region* region = m_target->getRegionByDestination(dest);
	const AutoloadBlocks::Slot& slot = m_autoloadSlots.at(dest);
	const std::string name = dest.name();

	const u32 start = slot.address;
	const u32 codeEnd = start + u32(newcodeInfo->binSize);
	const u32 bssStart = newcodeInfo->bssAlign != 0
		? ncp::rom::alignUp(codeEnd, u32(newcodeInfo->bssAlign)) : codeEnd;
	const u32 end = bssStart + u32(newcodeInfo->bssSize);
	const u32 total = end - start;

	if (region != nullptr && total > u32(region->maxsize))
	{
		std::ostringstream oss;
		oss << "Autoload block " << OSTR(name) << " needs " << total << " bytes, more than its "
		    << OSTRa("maxsize") << " of " << region->maxsize << ".";
		throw ncp::exception(oss.str());
	}

	if (slot.limit != 0 && end > slot.limit)
	{
		std::ostringstream oss;
		oss << "Autoload block " << OSTR(name) << " needs " << total << " bytes, but only "
		    << (slot.limit > start ? slot.limit - start : 0) << " are left in " << slot.area
		    << " after " << OSTR(Util::intToAddr(int(start), 8)) << ".";
		throw ncp::exception(oss.str());
	}

	if (slot.area == "DTCM")
		checkMainStack(dest, start, end);

	auto fail = [&](const std::string& what, u32 otherStart, u32 otherEnd) {
		std::ostringstream oss;
		oss << "Autoload block " << OSTR(name) << " at " << OSTR(Util::intToAddr(int(start), 8))
		    << " to " << OSTR(Util::intToAddr(int(end), 8)) << " overlaps " << what << ", at "
		    << OSTR(Util::intToAddr(int(otherStart), 8)) << " to "
		    << OSTR(Util::intToAddr(int(otherEnd), 8)) << ".";
		throw ncp::exception(oss.str());
	};

	for (std::size_t i = 0; i < m_originalAutoloads.size(); i++)
	{
		const ArmBin::AutoLoadEntry& entry = m_originalAutoloads[i];
		const u32 entryEnd = entry.address + entry.size + entry.bssSize;
		if (Util::overlaps(start, end, entry.address, entryEnd))
			fail("autoload entry al" + std::to_string(i), entry.address, entryEnd);
	}

	for (const ncp::rom::OverlayEntry& overlay : m_fileSystemManager->getOvtEntries())
	{
		const u32 overlayEnd = overlay.ramAddress + overlay.ramSize + overlay.bssSize;
		if (Util::overlaps(start, end, overlay.ramAddress, overlayEnd))
			fail("overlay " + std::to_string(overlay.overlayId), overlay.ramAddress, overlayEnd);
	}

	for (const PlacedBlock& block : m_placedBlocks)
	{
		if (Util::overlaps(start, end, block.start, block.end))
			fail(block.name == "main" ? std::string("the main region's new code") : "autoload block " + block.name,
				block.start, block.end);
	}

	std::vector<u8> payload(newcodeInfo->binSize);
	if (!payload.empty())
	{
		auto autogenIt = context.autogenDataInfoForDest->find(dest);
		const std::unique_ptr<AutogenDataInfo>* autogenInfo =
			autogenIt != context.autogenDataInfoForDest->end() ? &autogenIt->second : nullptr;
		writeNewcodeData(payload.data(), newcodeInfo, autogenInfo);
	}

	AutoloadBlocks::appendBlock(*getArm(), start, payload, end - codeEnd);
	m_placedBlocks.push_back({ name, start, end });
}

void PatchMaker::checkMainStack(Destination dest, u32 start, u32 end) const
{
	if (!m_mainStackLow || end <= *m_mainStackLow)
		return;

	std::ostringstream oss;
	oss << "Autoload block " << OSTR(dest.name()) << " at " << OSTR(Util::intToAddr(int(start), 8))
	    << " reaches the main thread's stack, which this game lets grow down to "
	    << OSTR(Util::intToAddr(int(*m_mainStackLow), 8)) << ".";
	if (start >= *m_mainStackLow)
		oss << OREASONNL "The game gives the stack all of DTCM its own data leaves, so there is no free "
		    << "DTCM to add code to. Thread setup also writes a check marker at "
		    << OSTR(Util::intToAddr(int(*m_mainStackLow), 8)) << " after the block is copied.";
	else
		oss << OREASONNL "Only " << (*m_mainStackLow - start) << " bytes are free below it.";
	throw ncp::exception(oss.str());
}

void PatchMaker::applyNewcodeToMainArm(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo, const PatchOperationContext& context)
{
	u32 newcodeAddr = m_newcodeAddrForDest[dest];

	// If more data needs to be added
	if ((newcodeInfo->binSize + newcodeInfo->bssSize) != 0)
	{
		ArmBin* bin = getArm();
		std::vector<u8>& data = bin->data();

		// Extend the ARM binary
		data.resize(data.size() + newcodeInfo->binSize + 12);

		// Write the new relocated code address
		u32 bssStart = newcodeAddr + newcodeInfo->binSize;
		if (newcodeInfo->bssAlign != 0)
			bssStart = ncp::rom::alignUp(bssStart, u32(newcodeInfo->bssAlign));
		u32 heapReloc = bssStart + newcodeInfo->bssSize;
		bin->write<u32>(m_arenalo, heapReloc);
		m_placedBlocks.push_back({ "main", newcodeAddr, heapReloc });

		u32 ramAddress = bin->getRamAddress();

		u32 autoloadListStart = bin->autoloadListStart();
		u32 autoloadListEnd = bin->autoloadListEnd();
		u32 binAutoloadListStart = autoloadListStart - ramAddress;
		u32 binAutoloadListEnd = autoloadListEnd - ramAddress;
		u32 binAutoloadStart = bin->autoloadStart() - ramAddress;

		std::vector<ArmBin::AutoLoadEntry>& autoloadList = bin->getAutoloadList();
		autoloadList.insert(autoloadList.begin(), ArmBin::AutoLoadEntry{
			.address = newcodeAddr,
			.size = u32(newcodeInfo->binSize),
			.bssSize = u32(newcodeInfo->bssSize),
			.dataOff = binAutoloadStart
		});

		// Write the new data
		if (newcodeInfo->binSize != 0)
		{
			// Move/offset the old autoload payload data forward by the size of our patch.
			// Source and destination overlap when binSize < (binAutoloadListStart - binAutoloadStart),
			// so memmove must be used here instead of memcpy.
			std::memmove(&data[binAutoloadStart + newcodeInfo->binSize], &data[binAutoloadStart], 
				binAutoloadListStart - binAutoloadStart);

			auto autogenDataIt = context.autogenDataInfoForDest->find(dest);
			const std::unique_ptr<AutogenDataInfo>* autogenPtr = 
				autogenDataIt != context.autogenDataInfoForDest->end() ? &autogenDataIt->second : nullptr;
			writeNewcodeData(&data[binAutoloadStart], newcodeInfo, autogenPtr);
		}

		// Set the new autoload list location
		bin->setAutoloadListStart(autoloadListStart + newcodeInfo->binSize);
		bin->setAutoloadListEnd(autoloadListEnd + newcodeInfo->binSize + 12);

		// Write the new autoload list after the new code. Three little-endian
		// words per entry, matching how ArmBin::refreshAutoloadData reads them.
		std::size_t writeAutoloadOff = binAutoloadListStart + newcodeInfo->binSize;
		for (const ArmBin::AutoLoadEntry& entry : autoloadList)
		{
			le::writeU32(data, writeAutoloadOff, entry.address);
			le::writeU32(data, writeAutoloadOff + 4, entry.size);
			le::writeU32(data, writeAutoloadOff + 8, entry.bssSize);
			writeAutoloadOff += 12;
		}
	}
}

void PatchMaker::applyNewcodeToOverlay(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo, const PatchOperationContext& context)
{
	const BuildTarget::Region* region = m_target->getRegionByDestination(dest);
	if (region == nullptr)
		throw ncp::exception("region of overlay " + std::to_string(dest.index()) + " set to add code could not be found!");

	// The hook and jump bridges of code in this overlay, which go at the end
	// of its new code like the main binary's.
	auto autogenDataIt = context.autogenDataInfoForDest->find(dest);
	const std::unique_ptr<AutogenDataInfo>* autogenInfo =
		autogenDataIt != context.autogenDataInfoForDest->end() ? &autogenDataIt->second : nullptr;

	switch (region->mode)
	{
	case BuildTarget::Mode::Append:
		handleAppendModeOverlay(dest, newcodeInfo, autogenInfo);
		break;
	case BuildTarget::Mode::Replace:
		handleReplaceModeOverlay(dest, newcodeInfo, autogenInfo);
		break;
	case BuildTarget::Mode::Create:
		handleCreateModeOverlay(dest, newcodeInfo, autogenInfo);
		break;
	}
}

void PatchMaker::handleAppendModeOverlay(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo,
	const std::unique_ptr<AutogenDataInfo>* autogenInfo)
{
	OverlayBin* bin = getOverlay(dest.index());
	auto& ovtEntries = m_fileSystemManager->getOvtEntries();
	auto& ovtEntry = ovtEntries[dest.index()];

	ovtEntry.compressedSize = 0;
	ovtEntry.flags = 0;

	std::vector<u8>& data = bin->data();
	std::size_t szData = data.size();

	std::size_t totalOvSize = szData + ovtEntry.bssSize + newcodeInfo->binSize + newcodeInfo->bssSize;
	
	// Find the region for this destination
	const BuildTarget::Region* region = m_target->getRegionByDestination(dest);
	if (region) {
		validateOverlaySize(dest, totalOvSize, *region);
	}

	if (newcodeInfo->binSize > 0)
	{
		std::size_t newSzData = szData + ovtEntry.bssSize + newcodeInfo->binSize;
		data.resize(newSzData);
		u8* pData = data.data();
		std::memset(&pData[szData], 0, ovtEntry.bssSize); // Keep original BSS as data
		
		// Write new code after BSS
		writeNewcodeData(&pData[szData + ovtEntry.bssSize], newcodeInfo, autogenInfo);
		
		ovtEntry.ramSize = newSzData;
		ovtEntry.bssSize = newcodeInfo->bssSize; // Set the BSS to our new code BSS
	}
	else
	{
		ovtEntry.bssSize += newcodeInfo->bssSize;
	}

	bin->setDirty(true);
}

void PatchMaker::handleReplaceModeOverlay(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo,
	const std::unique_ptr<AutogenDataInfo>* autogenInfo)
{
	OverlayBin* bin = getOverlay(dest.index());
	auto& ovtEntries = m_fileSystemManager->getOvtEntries();
	auto& ovtEntry = ovtEntries[dest.index()];

	u32 newcodeAddr = m_newcodeAddrForDest[dest];
	
	ovtEntry.ramAddress = newcodeAddr;
	ovtEntry.ramSize = newcodeInfo->binSize;
	ovtEntry.bssSize = newcodeInfo->bssSize;
	ovtEntry.staticInitStart = 0;
	ovtEntry.staticInitEnd = 0;
	ovtEntry.compressedSize = 0;
	ovtEntry.flags = 0;

	std::size_t totalOvSize = newcodeInfo->binSize + newcodeInfo->bssSize;
	
	// Find the region for this destination
	const BuildTarget::Region* region = m_target->getRegionByDestination(dest);
	if (region) {
		validateOverlaySize(dest, totalOvSize, *region);
	}

	std::vector<u8>& data = bin->data();
	
	// Write the new data
	if (newcodeInfo->binSize == 0)
	{
		data.clear();
	}
	else
	{
		data.resize(newcodeInfo->binSize);
		writeNewcodeData(data.data(), newcodeInfo, autogenInfo);
	}

	bin->setDirty(true);
}

void PatchMaker::handleCreateModeOverlay(Destination dest, const std::unique_ptr<NewcodeInfo>& newcodeInfo,
	const std::unique_ptr<AutogenDataInfo>* autogenInfo)
{
	const BuildTarget::Region* region = m_target->getRegionByDestination(dest);
	if (region == nullptr)
		throw ncp::exception("region of overlay " + std::to_string(dest.index()) + " set to create could not be found!");

	validateOverlaySize(dest, newcodeInfo->binSize + newcodeInfo->bssSize, *region);

	ncp::rom::OverlayEntry entry;
	entry.overlayId = dest.index();
	entry.ramAddress = m_newcodeAddrForDest[dest];
	entry.ramSize = u32(newcodeInfo->binSize);
	entry.bssSize = u32(newcodeInfo->bssSize);

	std::vector<u8> data(newcodeInfo->binSize);
	if (!data.empty())
		writeNewcodeData(data.data(), newcodeInfo, autogenInfo);

	m_fileSystemManager->createOverlayBin(entry, std::move(data));
}

// Helper methods implementation
ArmBin* PatchMaker::getArm() const
{
	return m_fileSystemManager->getArm();
}

OverlayBin* PatchMaker::getOverlay(std::size_t ovID) const
{
	return m_fileSystemManager->getOverlay(ovID);
}

ICodeBin* PatchMaker::getBinaryForDestination(int destination) const
{
	return (destination == -1) ?
		static_cast<ICodeBin*>(getArm()) :
		static_cast<ICodeBin*>(getOverlay(destination));
}

void PatchMaker::validateThumbInterworking(const std::unique_ptr<PatchInfo>& patch) const
{
	if (patch->destThumb != patch->srcThumb && !m_target->getArm9())
	{
		std::ostringstream oss;
		oss << "Cannot create thumb-interworking veneer: BLX not supported on armv4. At ";
		oss << OSTRa(patch->getPrettyName()) << " (" << OSTR(patch->unit->getSourcePath().string()) << ")";
		throw ncp::exception(oss.str());
	}
}

void PatchMaker::validateOverlaySize(Destination dest, std::size_t totalSize, const BuildTarget::Region& region) const
{
	if (totalSize > region.maxsize)
	{
		throw ncp::exception("Overlay " + std::to_string(dest.index()) + " exceeds max length of "
			+ std::to_string(region.maxsize) + " bytes, got " + std::to_string(totalSize) + " bytes.");
	}
}

void PatchMaker::writeNewcodeData(u8* destination, const std::unique_ptr<NewcodeInfo>& newcodeInfo, 
                                  const std::unique_ptr<AutogenDataInfo>* autogenInfo)
{
	std::size_t autogenDataSize = 0;
	if (autogenInfo != nullptr && *autogenInfo != nullptr)
		autogenDataSize = (*autogenInfo)->data.size();

	// Write the main patch data
	std::memcpy(destination, newcodeInfo->binData, newcodeInfo->binSize - autogenDataSize);
	
	// Write the autogenerated data if present
	if (autogenDataSize != 0)
	{
		std::memcpy(&destination[newcodeInfo->binSize - autogenDataSize], 
			(*autogenInfo)->data.data(), autogenDataSize);
	}
}

}
