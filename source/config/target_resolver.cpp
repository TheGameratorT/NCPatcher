#include "target_resolver.hpp"

#include <algorithm>
#include <sstream>

#include "../system/log.hpp"
#include "../system/except.hpp"
#include "../utils/glob.hpp"
#include "../modules/module_graph.hpp"

namespace fs = std::filesystem;

namespace ncp::config {

namespace {

std::string join(const std::vector<std::string>& parts, char separator)
{
	std::string out;
	for (const std::string& part : parts)
	{
		if (part.empty())
			continue;
		if (!out.empty())
			out += separator;
		out += part;
	}
	return out;
}

// Expands one level's worth of patterns.
//
// A leading '!' excludes rather than includes, and exclusions are applied after
// everything has matched, so the order of entries in the list does not change
// the outcome, which is what people expect from a list of paths and not what
// they would get from applying each entry in sequence.
std::vector<fs::path> expandPatterns(const std::vector<std::string>& patterns,
                                     const fs::path& baseDir, bool directoriesOnly, bool quiet)
{
	Glob::Options options;
	options.directoriesOnly = directoriesOnly;

	std::vector<fs::path> matched;
	std::vector<std::string> exclusions;

	for (const std::string& pattern : patterns)
	{
		if (pattern.starts_with('!'))
		{
			exclusions.push_back(pattern.substr(1));
			continue;
		}

		std::vector<fs::path> found = Glob::expand(pattern, baseDir, options);
		if (found.empty())
		{
			if (!quiet)
			{
				Log::out << OWARN << (Glob::hasWildcard(pattern)
					? "Pattern matched nothing: "
					: "Ignored non-existent path: ") << OSTR(pattern) << std::endl;
			}
			continue;
		}

		matched.insert(matched.end(), found.begin(), found.end());
	}

	if (exclusions.empty())
		return matched;

	std::vector<fs::path> out;
	out.reserve(matched.size());
	for (const fs::path& path : matched)
	{
		const std::string generic = path.generic_string();
		const bool excluded = std::any_of(exclusions.begin(), exclusions.end(),
			[&generic](const std::string& exclusion) { return Glob::match(exclusion, generic); });
		if (!excluded)
			out.push_back(path);
	}

	return out;
}

// Module paths arrive absolute, because the graph is shared by both targets and
// dumped for programs that never knew its working directory. Object files are
// laid out under the build directory by source path, though, so an absolute one
// turns into build/external/d_Projects_...; bringing it back inside the target's
// working directory keeps that legible.
fs::path relativeTo(const fs::path& base, const fs::path& path)
{
	if (base.empty() || !path.is_absolute())
		return path;

	std::error_code error;
	const fs::path relative = fs::relative(path, base, error);
	if (error || relative.empty())
		return path;

	// Anything that has to climb out of the working directory is left absolute:
	// "../../elsewhere/x.cpp" is not more legible than the path it came from.
	if (*relative.begin() == "..")
		return path;

	return relative;
}

void appendUnique(std::vector<fs::path>& list, const fs::path& path)
{
	if (std::find(list.begin(), list.end(), path) == list.end())
		list.push_back(path);
}

// "NAME=VALUE" and "NAME" both name NAME.
std::string_view defineName(std::string_view entry)
{
	const std::size_t equals = entry.find('=');
	return equals == std::string_view::npos ? entry : entry.substr(0, equals);
}

void applyDefines(DefineSet& defines, const ListOp& op, const char* origin)
{
	if (op.hasSet)
	{
		defines = DefineSet();
		for (const std::string& entry : op.set)
			defines.add(entry, origin, true);
	}

	for (const std::string& entry : op.remove)
		defines.remove(defineName(entry));

	for (const std::string& entry : op.append)
	{
		// A level redefining a name it set itself is a mistake worth reporting;
		// a level overriding one it inherited is the point of inheritance.
		const DefineSet::Define* existing = defines.find(defineName(entry));
		const bool sameLevel = existing != nullptr && existing->origin == origin;
		defines.add(entry, origin, sameLevel);
	}
}

// A runtime module's code is told which module it is in, so a header can pull
// in what was generated for that module by its name.
void markRuntimeModule(BuildTarget::Region& region)
{
	const std::string define = "-DNCP_RUNTIME_MODULE=" + region.runtimeName;
	for (std::string* flags : { &region.cFlags, &region.cppFlags, &region.asmFlags })
		*flags += (flags->empty() ? "" : " ") + define;
}

// Folds the module graph's per-region sources into the target that was just
// resolved.
//
// This runs after the declared regions are built rather than before, because a
// module region inherits the flags of the region it lands in, and because a
// module targeting an overlay nobody declared is a question the target has to
// answer, not the module.
void foldModuleSources(BuildTarget& out, const modules::TargetContribution& contribution,
                       const TargetConfig& target, const PathContext& paths)
{
	std::vector<Destination> missing;

	for (const auto& [destination, sources] : contribution.regionSources)
	{
		BuildTarget::Region* region = out.getRegionByDestination(destination);
		if (region == nullptr)
		{
			missing.push_back(destination);
			continue;
		}

		for (const fs::path& source : sources)
			appendUnique(region->sources, relativeTo(paths.targetWorkDir, source));
	}

	// Unlike an overlay, a runtime module has no size the game gives it to
	// protect, so a module may create one the project never declared. One the
	// project does declare takes the module's code, and the module's `file`
	// unless the project says where to write it.
	for (const auto& [name, runtime] : contribution.runtime)
	{
		const auto found = std::find_if(out.runtimeRegions.begin(), out.runtimeRegions.end(),
			[&](const BuildTarget::Region& region) { return region.runtimeName == name; });

		BuildTarget::Region* region;
		if (found != out.runtimeRegions.end())
		{
			region = &*found;
		}
		else
		{
			BuildTarget::Region created{};
			created.destination = Destination::runtime();
			created.mode = BuildTarget::Mode::Append;
			created.runtimeName = name;
			created.cFlags = out.cFlags;
			created.cppFlags = out.cppFlags;
			created.asmFlags = out.asmFlags;
			markRuntimeModule(created);
			out.runtimeRegions.push_back(std::move(created));
			region = &out.runtimeRegions.back();
		}

		if (region->files.empty() && region->outputs.empty())
			region->files = runtime.files;

		for (const fs::path& source : runtime.sources)
			appendUnique(region->sources, relativeTo(paths.targetWorkDir, source));
	}

	if (!missing.empty())
	{
		// Silently inventing the region is how a mistyped overlay id becomes
		// an overlay full of code the game never loads, and an invented
		// region has no size limit worth the name, so the first thing it would
		// do is let that code run past the end of its overlay into the next.
		std::ostringstream oss;
		oss << "Modules put code in ";
		bool first = true;
		for (Destination destination : missing)
		{
			oss << (first ? "" : ", ") << OSTR(destination.name());
			first = false;
		}
		oss << ", which the " << OSTR(target.name) << " target does not declare.";

		if (target.regionCatalog.configured())
		{
			oss << OREASONNL "Its " << OSTRa("region-catalog") << ", "
			    << OSTR(target.regionCatalog.value.string())
			    << ", does not list it either. Add it there if the game has it, "
			    << "or declare the region in the target with the size it may grow to.";
		}
		else
		{
			oss << OREASONNL "Add the region, or point " << OSTRa("region-catalog")
			    << " at a file listing the overlays this game has.";
		}
		throw ncp::exception(oss.str());
	}
}

// Regions that nothing ended up in.
//
// Only where the region does nothing but append: a `replace` region reserves
// space and an `overwrites` region blanks code, and both are meaningful with no
// sources at all.
//
// A catalog entry is dropped whenever it stays empty, because a catalog lists
// what the game has rather than what this project builds. A region the target
// wrote out itself is only dropped when modules are in play, where declaring
// one region per overlay a module might reach is exactly the chore the module
// system exists to remove.
void pruneEmptyRegions(BuildTarget& out, const TargetConfig& target,
                       bool usingModules, const TargetResolver::Options& options)
{
	// out.regions is built one-for-one, in order, from the target's regions
	// that are not runtime modules.
	std::vector<bool> fromCatalogs;
	for (const RegionConfig& regionConfig : target.regions)
	{
		if (!regionConfig.destination.isRuntime())
			fromCatalogs.push_back(regionConfig.fromCatalog);
	}

	const std::size_t before = out.regions.size() + out.runtimeRegions.size();
	std::size_t index = 0;

	out.regions.erase(std::remove_if(out.regions.begin(), out.regions.end(),
		[&](const BuildTarget::Region& region) {
			const bool fromCatalog = index < fromCatalogs.size() && fromCatalogs[index];
			index++;

			return region.sources.empty()
				&& region.mode == BuildTarget::Mode::Append
				&& region.overwrites.empty()
				&& (fromCatalog || usingModules);
		}), out.regions.end());

	// A runtime module with no code would be an image that patches nothing.
	out.runtimeRegions.erase(std::remove_if(out.runtimeRegions.begin(), out.runtimeRegions.end(),
		[](const BuildTarget::Region& region) { return region.sources.empty(); }),
		out.runtimeRegions.end());

	const std::size_t after = out.regions.size() + out.runtimeRegions.size();
	if (!options.quiet && after != before)
	{
		Log::FileOnly fileOnly;
		Log::out << OINFO << "Skipped " << (before - after)
		         << " empty region(s)." << std::endl;
	}
}

void describeList(std::ostringstream& oss, const char* name, const std::vector<std::string>& values)
{
	oss << name << '=' << join(values, '\x1f') << '\n';
}

} // namespace

BuildTarget TargetResolver::resolve(const ProjectConfig& config, const TargetConfig& target,
                                    const PathContext& paths,
                                    const modules::ModuleGraph* graph, const Options& options)
{
	BuildTarget out;
	BuildTargetBuilder::setArm9(out, target.arm9);

	const FlagLists projectFlags = FlagLists().inheritedBy(config.flags);
	const FlagLists targetFlags = projectFlags.inheritedBy(target.flags);

	DefineSet projectDefines;
	applyDefines(projectDefines, config.defines, "the project");
	DefineSet targetDefines = projectDefines;
	applyDefines(targetDefines, target.defines, "the target");

	// The modules speak after the target does. A module define that collides
	// with one the project wrote by hand is the project's to keep, but it is
	// also exactly the kind of thing nobody notices, so it is reported.
	const modules::TargetContribution* contribution = nullptr;
	if (graph != nullptr && !graph->empty())
	{
		contribution = &graph->contribution(target.arm9);
		for (const modules::ResolvedDefine& define : contribution->defines)
		{
			DefineSet::Define entry;
			entry.name = define.name;
			entry.value = define.value;
			entry.hasValue = define.hasValue;
			entry.origin = define.origin;

			const DefineSet::Define* existing = targetDefines.find(entry.name);
			const bool conflicts = existing != nullptr &&
				(existing->value != entry.value || existing->hasValue != entry.hasValue);
			targetDefines.add(std::move(entry), conflicts && !options.quiet);
		}
	}

	out.arenaLo = int(target.arenaLo.value);
	out.symbols = target.symbols.value;

	const std::vector<std::string> targetDefineFlags = targetDefines.toFlags();
	auto joinFlags = [](const std::vector<std::string>& common,
	                    const std::vector<std::string>& specific,
	                    const std::vector<std::string>& defines) {
		std::vector<std::string> all;
		all.reserve(common.size() + specific.size() + defines.size());
		all.insert(all.end(), common.begin(), common.end());
		all.insert(all.end(), specific.begin(), specific.end());
		all.insert(all.end(), defines.begin(), defines.end());
		return join(all, ' ');
	};

	out.cFlags = joinFlags(targetFlags.common, targetFlags.c, targetDefineFlags);
	out.cppFlags = joinFlags(targetFlags.common, targetFlags.cpp, targetDefineFlags);
	out.asmFlags = joinFlags(targetFlags.common, targetFlags.asm_, targetDefineFlags);

	// Comma-joined because it is handed to gcc as one -Wl, argument. v1 wrote
	// the commas by hand and the reader splits on them, so the two schemas
	// produce the same string.
	out.ldFlags = join(targetFlags.ld, ',');

	const std::vector<std::string> includePatterns =
		target.includes.applyTo(config.includes.applyTo({}));
	out.includes = expandPatterns(includePatterns, paths.targetWorkDir, true, options.quiet);

	if (contribution != nullptr)
	{
		for (const fs::path& include : contribution->includes)
			appendUnique(out.includes, relativeTo(paths.targetWorkDir, include));
	}


	bool dtcmUnsized = false;
	for (const RegionConfig& regionConfig : target.regions)
	{
		BuildTarget::Region region;
		region.destination = regionConfig.destination;
		if (region.destination == Destination::dtcm() && !regionConfig.maxsize.configured())
			dtcmUnsized = true;
		region.runtimeName = regionConfig.runtimeName;
		region.mode = BuildTarget::Mode(regionConfig.mode);
		region.compress = regionConfig.compress;
		region.address = regionConfig.address.value;
		region.maxsize = int(regionConfig.maxsize.configured()
			? regionConfig.maxsize.value : 0x100000u);

		region.overwrites.reserve(regionConfig.overwrites.size());
		for (const Overwrite& overwrite : regionConfig.overwrites)
			region.overwrites.push_back({ overwrite.startAddress, overwrite.endAddress });

		DefineSet regionDefines = targetDefines;
		applyDefines(regionDefines, regionConfig.defines, "the region");

		const FlagLists regionFlags = targetFlags.inheritedBy(regionConfig.flags);
		const std::vector<std::string> regionDefineFlags = regionDefines.toFlags();
		region.cFlags = joinFlags(regionFlags.common, regionFlags.c, regionDefineFlags);
		region.cppFlags = joinFlags(regionFlags.common, regionFlags.cpp, regionDefineFlags);
		region.asmFlags = joinFlags(regionFlags.common, regionFlags.asm_, regionDefineFlags);

		region.sources = expandPatterns(regionConfig.sources.applyTo({}), paths.targetWorkDir, false, options.quiet);

		if (region.destination.isRuntime())
		{
			region.files = regionConfig.files;
			for (const std::string& output : regionConfig.outputs)
			{
				fs::path path = fs::path(output);
				if (path.is_relative())
					path = paths.targetWorkDir / path;
				region.outputs.push_back(path.lexically_normal());
			}

			markRuntimeModule(region);
			out.runtimeRegions.push_back(std::move(region));
			continue;
		}

		if (region.compress && !region.destination.isOverlay())
		{
			// Only overlays are compressible: the ARM9 binary's compression is
			// described by ModuleParams and undone on load, and re-doing it
			// would mean rewriting the autoload machinery this tool patches.
			Log::out << OWARN << OSTRa("compress") << " applies to overlays; region "
			         << OSTR(regionConfig.dest) << " will be written uncompressed." << std::endl;
			region.compress = false;
		}

		out.regions.push_back(std::move(region));
	}

	if (contribution != nullptr)
		foldModuleSources(out, *contribution, target, paths);

	pruneEmptyRegions(out, target, contribution != nullptr, options);

	for (const BuildTarget::Region& region : out.regions)
	{
		const Destination::Kind kind = region.destination.kind();
		if (!target.arm9 && (kind == Destination::Kind::Itcm || kind == Destination::Kind::Dtcm))
		{
			std::ostringstream oss;
			oss << "Region " << OSTR(region.destination.name()) << " is in the "
			    << OSTR(target.name) << " target, but only the ARM9 has "
			    << (kind == Destination::Kind::Itcm ? "ITCM" : "DTCM") << "."
			    << OREASONNL "Name the ARM7's blocks by their index in its autoload list, as in "
			    << OSTRa("al0") << ".";
			throw ncp::exception(oss.str());
		}

		// The stacks grow down from the top of DTCM by sizes the binary does
		// not record anywhere NCPatcher can read, so how much of it is free is
		// something only the project or its region catalog can say.
		if (region.destination == Destination::dtcm() && dtcmUnsized)
		{
			std::ostringstream oss;
			oss << "Region " << OSTR("dtcm") << " needs a " << OSTRa("maxsize") << "."
			    << OREASONNL "The stacks grow down from the top of DTCM, so the space after "
			    << "its data is only free up to them. Give the region, or the region "
			    << "catalog, the size the stacks leave.";
			throw ncp::exception(oss.str());
		}
	}

	for (const BuildTarget::Region& region : out.runtimeRegions)
	{
		if (region.files.empty() && region.outputs.empty())
		{
			std::ostringstream oss;
			oss << "The runtime module " << OSTR("rt:" + region.runtimeName)
			    << " is not written anywhere."
			    << OREASONNL "Give its region a " << OSTRa("file") << " in NitroFS, an "
			    << OSTRa("output") << " path on disk, or both. A module that creates it "
			    << "declares its " << OSTRa("file") << " under " << OSTRa("runtime") << ".";
			throw ncp::exception(oss.str());
		}
	}

	return out;
}

std::string TargetResolver::describe(const ProjectConfig& config, const BuildTarget& resolved)
{
	std::ostringstream oss;

	oss << "target=" << (resolved.getArm9() ? "arm9" : "arm7") << '\n';
	oss << "toolchain=" << config.toolchain.value << '\n';
	oss << "arenaLo=" << resolved.arenaLo << '\n';
	oss << "symbols=" << resolved.symbols.generic_string() << '\n';
	oss << "cFlags=" << resolved.cFlags << '\n';
	oss << "cppFlags=" << resolved.cppFlags << '\n';
	oss << "asmFlags=" << resolved.asmFlags << '\n';
	oss << "ldFlags=" << resolved.ldFlags << '\n';

	std::vector<std::string> includes;
	includes.reserve(resolved.includes.size());
	for (const fs::path& include : resolved.includes)
		includes.push_back(include.generic_string());
	describeList(oss, "includes", includes);

	for (const BuildTarget::Region& region : resolved.regions)
	{
		oss << "region " << region.destination.name()
		    << " mode=" << int(region.mode)
		    << " address=" << region.address
		    << " maxsize=" << region.maxsize
		    << " compress=" << int(region.compress) << '\n';
		oss << "  c=" << region.cFlags << '\n';
		oss << "  cpp=" << region.cppFlags << '\n';
		oss << "  asm=" << region.asmFlags << '\n';
		for (const BuildTarget::Overwrites& overwrite : region.overwrites)
			oss << "  overwrite=" << overwrite.startAddress << ':' << overwrite.endAddress << '\n';
	}

	// Only written when there is something to write, so that the hash of every
	// target without runtime modules stays what it was.
	for (const BuildTarget::Region& region : resolved.runtimeRegions)
	{
		oss << "runtime " << region.runtimeName << '\n';
		oss << "  c=" << region.cFlags << '\n';
		oss << "  cpp=" << region.cppFlags << '\n';
		oss << "  asm=" << region.asmFlags << '\n';
	}

	return oss.str();
}

std::string TargetResolver::describeProject(const ProjectConfig& config,
                                            const std::vector<std::string>& commandLineDefines)
{
	std::ostringstream oss;

	oss << "toolchain=" << config.toolchain.value << '\n';
	oss << "backup=" << config.backupDir.value.generic_string() << '\n';
	oss << "filesystem=" << config.filesystemDir.value.generic_string() << '\n';
	oss << "rom=" << config.romFile.value.generic_string() << '\n';

	// The command-line defines belong here rather than in a target: they reach
	// every compiler invocation, and changing them has to invalidate every
	// object that was built without them.
	describeList(oss, "cli-defines", commandLineDefines);

	return oss.str();
}

} // namespace ncp::config
