// Tests for source/modules/**.
//
// The module system's failure modes are the ones the Python prototype had and
// could not see: a component name written twice, two modules claiming the same
// source file, a project retargeting something the module said it must not.
// None of those crash (they produce a build that is quietly not the one
// anybody asked for) so most of what is checked here is that they are
// reported at all, and that the report names both halves of the problem.
//
// Run via ctest, or directly: ./modules_test

#include "../source/config/config_loader.hpp"
#include "../source/config/target_resolver.hpp"
#include "../source/modules/module_resolver.hpp"
#include "../source/modules/module_dump.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace ncp;
using namespace ncp::modules;

static int g_failures = 0;

static void check(bool condition, const std::string& what)
{
	if (!condition)
	{
		std::cout << "FAIL: " << what << "\n";
		g_failures++;
	}
}

static bool contains(const std::string& haystack, const std::string& needle)
{
	return haystack.find(needle) != std::string::npos;
}

static void write(const fs::path& path, const std::string& text)
{
	fs::create_directories(path.parent_path());
	std::ofstream out(path, std::ios::binary);
	out << text;
}

template <typename F>
static std::string errorFrom(F&& body)
{
	try {
		body();
	} catch (const std::exception& e) {
		return e.what();
	}
	return {};
}

// Builds a project tree with two modules and returns its root.
//
// `alpha` sweeps its whole source directory into the main binary and pulls two
// files out of it by component, which is the shape every real module has: a
// catch-all plus the exceptions.
static fs::path makeProject(const fs::path& root)
{
	fs::remove_all(root);

	write(root / "modules" / "alpha" / "module.yaml", R"YAML(id: Alpha
name: Alpha
description: The first one.
authors: [someone]
defines: [ALPHA_ON]
level-data:
  canFly: flag
  canDie: u32
nitrofs:
  dir: nitrofs
  layered: true
  base-variant: en
targets:
  - arm9:
      includes: "include"
      sources: "source/**"
components:
  - Scene:
      target: arm9(9)
      sources: "source/scene.cpp"
      defines: ALPHA_SCENE=1
      files: ["data/scene.bin"]
      objects:
        - name: SceneObject
          type: scene
  - Extra:
      target: "!arm9(12)"
      sources: "source/extra.cpp"
  - Flagged:
      defines: ALPHA_FLAG
)YAML");
	write(root / "modules" / "alpha" / "include" / "alpha.h", "\n");
	write(root / "modules" / "alpha" / "source" / "main.cpp", "\n");
	write(root / "modules" / "alpha" / "source" / "scene.cpp", "\n");
	write(root / "modules" / "alpha" / "source" / "extra.cpp", "\n");

	write(root / "modules" / "beta" / "module.yaml", R"YAML(id: Beta
targets:
  - arm7:
      sources: "source7/*"
components:
  - Needy:
      target: arm7
      requires: Alpha.Scene
)YAML");
	write(root / "modules" / "beta" / "source7" / "b.cpp", "\n");

	return root;
}

static const char* CATALOG = R"YAML(version: 1
regions:
  - dest: ov9
    maxsize: 0x4000
  - dest: ov12
    maxsize: 0x8000
  - dest: ov40
    maxsize: 0x1000
)YAML";

// The same project, but taking its overlays from a catalog instead of naming
// every one of them. This is the shape a module-driven project actually has.
static const char* PROJECT_HEAD_CATALOG = R"YAML(version: 2
rom:
  dir: rom
  backup: backup
targets:
  arm9:
    build: build/arm9
    region-catalog: overlays9.yaml
    regions:
      - dest: main
        sources: []
  arm7:
    build: build/arm7
    regions:
      - dest: main
        sources: []
)YAML";

static const char* PROJECT_HEAD = R"YAML(version: 2
rom:
  dir: rom
  backup: backup
targets:
  arm9:
    build: build/arm9
    regions:
      - dest: main
        sources: []
  arm7:
    build: build/arm7
    regions:
      - dest: main
        sources: []
)YAML";

static config::ProjectConfig load(const fs::path& root, const std::string& modulesSection)
{
	write(root / "ncpatcher.yaml", std::string(PROJECT_HEAD) + modulesSection);
	return config::load(root / "ncpatcher.yaml", root, {});
}

static config::ProjectConfig loadWithCatalog(const fs::path& root, const std::string& modulesSection,
                                             const char* catalog = CATALOG)
{
	write(root / "overlays9.yaml", catalog);
	write(root / "ncpatcher.yaml", std::string(PROJECT_HEAD_CATALOG) + modulesSection);
	return config::load(root / "ncpatcher.yaml", root, {});
}

static ModuleGraph resolveQuiet(const config::ProjectConfig& config, const fs::path& root)
{
	ResolveOptions options;
	options.quiet = true;
	return resolve(config.modules, root, options);
}

// The happy path ---------------------------------------------------------

static void testResolvesTheGraph(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled: [alpha, beta]
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	check(graph.modules().size() == 2, "both modules are in the graph");

	const ResolvedModule* alpha = graph.find("Alpha");
	check(alpha != nullptr, "a module is findable by id as well as by key");
	check(alpha != nullptr && alpha->key == "alpha", "the id and the key both reach the same module");

	const TargetContribution& arm9 = graph.contribution(true);

	// MODULE_<ID> and the module's own defines land on the processor it targets.
	const auto hasDefine = [](const TargetContribution& c, const std::string& name) {
		return std::any_of(c.defines.begin(), c.defines.end(),
			[&](const ResolvedDefine& d) { return d.name == name; });
	};
	check(hasDefine(arm9, "MODULE_ALPHA"), "MODULE_<ID> is defined for the processor the module targets");
	check(hasDefine(arm9, "ALPHA_ON"), "a module-level define reaches the target");
	check(hasDefine(arm9, "ALPHA_SCENE"), "a component define reaches the target");
	check(hasDefine(arm9, "ALPHA_FLAG"), "a component with no target still contributes its defines");
	check(!hasDefine(graph.contribution(false), "MODULE_ALPHA"),
		"a module that targets only arm9 does not define itself for arm7");
	check(hasDefine(graph.contribution(false), "MODULE_BETA"), "arm7 gets its own module's define");

	check(arm9.includes.size() == 1, "the module's include directory is contributed once");

	// The catch-all sweeps source/**, but the two files a component claimed go
	// where the component said instead. This is the behavior the whole design
	// turns on: a module names a directory, and its components carve exceptions
	// out of it.
	const auto names = [](const std::vector<fs::path>& paths) {
		std::vector<std::string> out;
		for (const fs::path& path : paths)
			out.push_back(path.filename().string());
		std::sort(out.begin(), out.end());
		return out;
	};

	check(names(arm9.regionSources.at(Destination::main())) == std::vector<std::string>({ "main.cpp" }),
		"the catch-all keeps only what no component claimed");
	check(names(arm9.regionSources.at(Destination::overlay(9))) == std::vector<std::string>({ "scene.cpp" }),
		"a component's source goes to the component's overlay");
	check(names(arm9.regionSources.at(Destination::overlay(12))) == std::vector<std::string>({ "extra.cpp" }),
		"a locked component's source goes where the module locked it");
}

static void testFoldsIntoTheTarget(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = loadWithCatalog(root, R"YAML(modules:
  enabled: [alpha, beta]
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const BuildTarget target =
		config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);

	check(target.regions.size() == 3, "the overlays a module targeted became regions");
	check(target.getRegionByDestination(Destination::overlay(9)) != nullptr, "a catalog region carries its overlay id");
	check(target.getRegionByDestination(Destination::overlay(9))->maxsize == 0x4000,
		"and the limit the catalog gave it");
	check(target.getRegionByDestination(Destination::overlay(40)) == nullptr,
		"a catalog overlay nothing was built into is not a region at all");
	check(contains(target.cppFlags, "-DMODULE_ALPHA"), "module defines reach the compiler flags");

	// Absolute in the graph, relative in the target: object files are laid out
	// by source path, and an absolute one lands in build/external/<mangled>.
	const BuildTarget::Region* main = target.getMainRegion();
	check(main != nullptr && !main->sources.empty(), "the main region has the module's sources");
	check(main != nullptr && !main->sources.front().is_absolute(),
		"a module source inside the project is made relative again");
}

// A region that only ever appends and never received anything is noise the
// module system is meant to delete, but one that reserves space or blanks
// code means something with no sources at all.
static void testPrunesOnlyEmptyAppendRegions(const fs::path& root)
{
	makeProject(root);
	write(root / "ncpatcher.yaml", R"YAML(version: 2
rom:
  dir: rom
  backup: backup
modules:
  enabled: [alpha]
targets:
  arm9:
    build: build/arm9
    regions:
      - dest: main
        sources: []
      - dest: ov9
        sources: []
      - dest: ov12
        sources: []
      - dest: ov30
        sources: []
      - dest: ov31
        sources: []
        overwrites: [[0x02000000, 0x02000100]]
      - dest: ov32
        mode: replace
        sources: []
)YAML");
	const config::ProjectConfig config = config::load(root / "ncpatcher.yaml", root, {});
	const ModuleGraph graph = resolveQuiet(config, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const BuildTarget target =
		config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);

	check(target.getRegionByDestination(Destination::overlay(30)) == nullptr, "an empty append region is dropped");
	check(target.getRegionByDestination(Destination::overlay(31)) != nullptr, "an overwrites region survives having no sources");
	check(target.getRegionByDestination(Destination::overlay(32)) != nullptr, "a replace region survives having no sources");
	check(target.getRegionByDestination(Destination::overlay(9)) != nullptr, "a declared region a module filled is kept");
}

// Project overrides ------------------------------------------------------

static void testProjectOverrides(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha:
        components:
          Scene: { target: arm9, defines: { ALPHA_SCENE: 7 } }
          Flagged: false
    - beta: false
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	const ResolvedModule* alpha = graph.find("alpha");
	check(alpha != nullptr, "the module resolved");

	const ResolvedComponent* scene = alpha->findComponent("Scene");
	check(scene != nullptr && scene->target.destination.isMain(), "the project retargeted the component");
	check(scene != nullptr && scene->targetOrigin == TargetOrigin::Project,
		"the graph remembers that the project chose the target");

	const ResolvedComponent* flagged = alpha->findComponent("Flagged");
	check(flagged != nullptr && !flagged->enabled, "a component can be switched off");
	check(flagged != nullptr && !flagged->disabledReason.empty(), "a disabled component says why");

	const auto& defines = graph.contribution(true).defines;
	const auto it = std::find_if(defines.begin(), defines.end(),
		[](const ResolvedDefine& d) { return d.name == "ALPHA_SCENE"; });
	check(it != defines.end() && it->value == "7", "a project override replaces the define's value");
	check(std::none_of(defines.begin(), defines.end(),
		[](const ResolvedDefine& d) { return d.name == "ALPHA_FLAG"; }),
		"a disabled component contributes no defines");

	// The disabled module was never read, so nothing of it reaches the build,
	// but it is still listed, because "why did this contribute nothing" is a
	// question worth being able to answer.
	const ResolvedModule* beta = graph.find("beta");
	check(beta != nullptr && beta->def == nullptr, "a disabled module is listed but not read");
	check(std::none_of(graph.contribution(false).defines.begin(),
		graph.contribution(false).defines.end(),
		[](const ResolvedDefine& d) { return d.name == "MODULE_BETA"; }),
		"a disabled module defines nothing");
}

// A locked target is the module saying the choice is not the project's to make.
// The prototype swallowed the override; saying so is the whole fix.
static void testLockedTargetRefusesOverride(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha:
        components:
          Extra: { target: arm9(40) }
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	const ResolvedComponent* extra = graph.find("alpha")->findComponent("Extra");
	check(extra != nullptr && extra->target.destination == Destination::overlay(12), "a locked target is not moved");
	check(extra != nullptr && extra->targetOrigin == TargetOrigin::OverrideRefused,
		"the refusal is recorded rather than silently applied");
}

// Errors -----------------------------------------------------------------

static void testDuplicateComponentIsAnError(const fs::path& root)
{
	makeProject(root);
	write(root / "modules" / "alpha" / "module.yaml", R"YAML(id: Alpha
targets:
  - arm9:
      sources: "source/**"
components:
  - Twice:
      target: arm9
      sources: "source/scene.cpp"
  - Twice:
      target: arm9
      sources: "source/extra.cpp"
)YAML");
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [alpha]\n");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });

	check(contains(error, "Twice"), "the duplicate component is named");
	check(contains(error, "more than once"), "the duplicate is reported as one");
	check(contains(error, "module.yaml:"), "the report points at the file");
}

static void testTwoClaimantsIsAnError(const fs::path& root)
{
	makeProject(root);
	write(root / "modules" / "beta" / "module.yaml", R"YAML(id: Beta
targets:
  - arm9:
      sources: "../alpha/source/*"
components:
  - Thief:
      target: arm9(20)
      sources: "../alpha/source/scene.cpp"
)YAML");
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [alpha, beta]\n");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });

	check(contains(error, "scene.cpp"), "the contested file is named");
	check(contains(error, "Alpha.Scene"), "the first claimant is named");
	check(contains(error, "Beta.Thief"), "the second claimant is named");
	check(contains(error, "ov9") && contains(error, "ov20"), "both destinations are named");
}

static void testMissingModuleIsAnError(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [alpha, ghost]\n");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });

	check(contains(error, "ghost"), "the missing module is named");
	check(contains(error, "optional: true"), "the way to say it may be absent is offered");
}

static void testOptionalModuleIsSkipped(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha
    - ghost: { optional: true }
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);
	check(graph.modules().size() == 1, "an optional module that is not installed is skipped");
}

static void testUnknownComponentOverrideIsAnError(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha:
        components:
          Nope: false
)YAML");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "Nope"), "an override of a component that does not exist is reported");
}

static void testDefineOverrideMustMatchADeclaredDefine(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha:
        components:
          Scene: { defines: { INVENTED: 1 } }
)YAML");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "INVENTED"), "overriding a define the component never had is reported");
}

static void testDisabledRequirementIsAnError(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - alpha:
        components:
          Scene: false
    - beta
)YAML");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "Beta.Needy"), "the component with the unmet requirement is named");
	check(contains(error, "Alpha.Scene"), "the requirement is named");
	check(contains(error, "disabled"), "the reason is that it is disabled");
}

static void testInvalidIdIsAnError(const fs::path& root)
{
	makeProject(root);
	write(root / "modules" / "alpha" / "module.yaml", "id: 9Lives\ntargets:\n  - arm9:\n      sources: \"source/*\"\n");
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [alpha]\n");
	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "9Lives"), "an id that cannot become a define name is reported");
}

// Silently inventing the region is how a mistyped overlay id turns into an
// overlay full of code the game never loads.
static void testUndeclaredRegionIsAnError(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [alpha]\n");
	const ModuleGraph graph = resolveQuiet(config, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const std::string error = errorFrom([&] {
		(void)config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);
	});
	check(contains(error, "ov9"), "the overlay nobody declared is named");
	check(contains(error, "region-catalog"), "the way to declare it is offered");
}

// The region catalog ------------------------------------------------------

// The point of the catalog: the project says where code goes, the catalog says
// how far it may grow, and neither has to restate the other.
static void testCatalogSuppliesTheLimit(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = loadWithCatalog(root, R"YAML(modules:
  enabled: [alpha]
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const BuildTarget target =
		config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);

	const BuildTarget::Region* ov9 = target.getRegionByDestination(Destination::overlay(9));
	check(ov9 != nullptr, "the module's overlay came from the catalog");
	check(ov9->maxsize == 0x4000, "with the catalog's limit rather than a default");

	// The catalog lists three overlays and the modules reach two of them. The
	// third must not survive: an empty region with a real limit is still an
	// overlay the patcher would go and write.
	check(target.getRegionByDestination(Destination::overlay(40)) == nullptr, "an unused catalog entry is dropped");
}

// A project that disagrees with the catalog wins, because it is the one that
// knows what it is building.
static void testTargetOverridesTheCatalog(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = loadWithCatalog(root, R"YAML(modules:
  enabled: [alpha]
)YAML");

	// Re-read with the target naming ov9 itself, at a size the catalog does not
	// give it.
	write(root / "ncpatcher.yaml", std::string(R"YAML(version: 2
rom:
  dir: rom
  backup: backup
targets:
  arm9:
    build: build/arm9
    region-catalog: overlays9.yaml
    regions:
      - dest: main
        sources: []
      - dest: ov9
        maxsize: 0x2000
  arm7:
    build: build/arm7
    regions:
      - dest: main
        sources: []
)YAML") + "modules:\n  enabled: [alpha]\n");

	const config::ProjectConfig overridden = config::load(root / "ncpatcher.yaml", root, {});
	const ModuleGraph graph = resolveQuiet(overridden, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const BuildTarget target =
		config::TargetResolver::resolve(overridden, overridden.arm9, paths, &graph, quiet);

	const BuildTarget::Region* ov9 = target.getRegionByDestination(Destination::overlay(9));
	check(ov9 != nullptr && ov9->maxsize == 0x2000, "the target's own maxsize wins");
	check(config.arm9.regions.size() > 0, "the catalog-only load still resolved");
}

// An overlay in neither the catalog nor the target is still an error. This is
// the case auto-create-regions used to paper over, and papering over it is how
// code ends up running off the end of an overlay into its neighbor.
static void testOverlayMissingFromCatalogIsAnError(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = loadWithCatalog(root, R"YAML(modules:
  enabled: [alpha]
)YAML", R"YAML(version: 1
regions:
  - dest: ov12
    maxsize: 0x8000
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const std::string error = errorFrom([&] {
		(void)config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);
	});
	check(contains(error, "ov9"), "the overlay nobody listed is named");
	check(contains(error, "overlays9.yaml"), "the catalog that failed to list it is named");
}

static void testMissingCatalogFileIsAnError(const fs::path& root)
{
	makeProject(root);
	const std::string error = errorFrom([&] {
		write(root / "ncpatcher.yaml", std::string(PROJECT_HEAD_CATALOG) + "modules:\n  enabled: [alpha]\n");
		fs::remove(root / "overlays9.yaml");
		(void)config::load(root / "ncpatcher.yaml", root, {});
	});
	check(contains(error, "overlays9.yaml"), "the catalog it could not find is named");
}

// Runtime modules ---------------------------------------------------------

static void testParsesRuntimeTargets()
{
	TargetRef ref;
	std::string error;
	check(parseTargetRef("arm9(rt:actors)", ref, error), "arm9(rt:<name>) parses");
	check(ref.isRuntime() && ref.runtime == "actors", "and names the runtime module");
	check(ref.str() == "arm9(rt:actors)", "it prints as it was written");
	check(ref.regionName() == "rt:actors", "its region is spelled as a region's dest is");

	check(parseTargetRef("!arm7(rt:sound_2)", ref, error) && ref.locked && !ref.arm9,
		"a runtime target can be locked, and be on arm7");

	error.clear();
	check(!parseTargetRef("arm9(rt:a-b)", ref, error) && contains(error, "letters"),
		"a runtime name with other characters is refused");
	check(!parseTargetRef("arm9(rt:)", ref, error), "an empty runtime name is refused");
}

static void testParsesAutoloadTargets()
{
	TargetRef ref;
	std::string error;
	check(parseTargetRef("arm9(itcm)", ref, error) && ref.destination == Destination::itcm(),
		"arm9(itcm) parses");
	check(ref.str() == "arm9(itcm)" && ref.regionName() == "itcm", "and prints as it was written");
	check(parseTargetRef("arm9(dtcm)", ref, error) && ref.destination == Destination::dtcm(),
		"arm9(dtcm) parses");
	check(parseTargetRef("arm7(al1)", ref, error) && ref.destination == Destination::autoload(1) && !ref.arm9,
		"arm7(al1) parses");
	check(ref.str() == "arm7(al1)" && ref.regionName() == "al1", "and prints as it was written");

	error.clear();
	check(!parseTargetRef("arm9(alx)", ref, error) && contains(error, "not a number"),
		"an autoload index must be a number");
}

// How far a block the game has may grow is game knowledge, so the catalog
// can say it, and the project's own regions pick it up.
static void testCatalogSizesAutoloadBlocks(const fs::path& root)
{
	auto project = [&](const char* arm9Regions, const char* arm7Regions, const char* catalog) {
		write(root / "regions9.yaml", catalog);
		write(root / "ncpatcher.yaml", std::string(R"YAML(version: 2
rom:
  dir: rom
  backup: backup
targets:
  arm9:
    build: build/arm9
    region-catalog: regions9.yaml
    regions:
      - dest: main
        sources: []
)YAML") + arm9Regions + R"YAML(  arm7:
    build: build/arm7
    regions:
      - dest: main
        sources: []
)YAML" + arm7Regions);
		return config::load(root / "ncpatcher.yaml", root, {});
	};

	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;

	const char* catalog = R"YAML(version: 1
regions:
  - dest: itcm
    maxsize: 0x60
  - dest: dtcm
    maxsize: 0x1000
  - dest: al3
    maxsize: 0x100
)YAML";

	{
		const config::ProjectConfig config = project(
			"      - dest: itcm\n        sources: []\n      - dest: dtcm\n        sources: []\n", "", catalog);
		const BuildTarget target = config::TargetResolver::resolve(config, config.arm9, paths, nullptr, quiet);
		const BuildTarget::Region* itcm = target.getRegionByDestination(Destination::itcm());
		const BuildTarget::Region* dtcm = target.getRegionByDestination(Destination::dtcm());
		check(itcm != nullptr && itcm->maxsize == 0x60, "itcm takes its maxsize from the catalog");
		check(dtcm != nullptr && dtcm->maxsize == 0x1000, "dtcm too, which then needs none of its own");
		check(target.getRegionByDestination(Destination::autoload(3)) == nullptr,
			"an autoload entry nothing uses is dropped");
	}

	{
		const config::ProjectConfig config = project("      - dest: dtcm\n        sources: []\n", "",
			"version: 1\nregions:\n  - dest: itcm\n    maxsize: 0x60\n");
		const std::string error = errorFrom([&] {
			(void)config::TargetResolver::resolve(config, config.arm9, paths, nullptr, quiet);
		});
		check(contains(error, "maxsize"), "dtcm with a maxsize from nowhere is refused");
	}

	{
		const std::string error = errorFrom([&] {
			(void)project("", "", "version: 1\nregions:\n  - dest: itcm\n    address: 0x01FF8000\n");
		});
		check(contains(error, "does not apply"), "a catalog cannot place an autoload block");
	}

	{
		const config::ProjectConfig config = project("", "      - dest: itcm\n        sources: []\n", catalog);
		const std::string error = errorFrom([&] {
			(void)config::TargetResolver::resolve(config, config.arm7, paths, nullptr, quiet);
		});
		check(contains(error, "only the ARM9"), "the ARM7 has no ITCM");
	}
}

// `gamma` creates rt:actors and puts code in it two ways; `delta` adds to it
// from outside, which is how a game module extends a module's actors.
static void makeRuntimeModules(const fs::path& root, bool declare = true)
{
	write(root / "modules" / "gamma" / "module.yaml", std::string(R"YAML(id: Gamma
)YAML") + (declare ? R"YAML(runtime:
  actors:
    file: ncprt/actors.ncrt
)YAML" : "") + R"YAML(targets:
  - arm9(rt:actors):
      sources: "rt/*"
components:
  - Boss:
      target: arm9(rt:actors)
      sources: "boss/boss.cpp"
      objects: [BossObject]
)YAML");
	write(root / "modules" / "gamma" / "rt" / "actor.cpp", "\n");
	write(root / "modules" / "gamma" / "boss" / "boss.cpp", "\n");

	write(root / "modules" / "delta" / "module.yaml", R"YAML(id: Delta
components:
  - Extra:
      target: arm9(rt:actors)
      sources: "extra.cpp"
)YAML");
	write(root / "modules" / "delta" / "extra.cpp", "\n");
}

static BuildTarget resolveArm9(const config::ProjectConfig& config, const ModuleGraph& graph,
                               const fs::path& root)
{
	PathContext paths;
	paths.workDir = root;
	paths.targetWorkDir = root;
	config::TargetResolver::Options quiet;
	quiet.quiet = true;
	return config::TargetResolver::resolve(config, config.arm9, paths, &graph, quiet);
}

static void testModuleCreatesRuntimeModule(const fs::path& root)
{
	makeProject(root);
	makeRuntimeModules(root);
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [gamma, delta]\n");
	const ModuleGraph graph = resolveQuiet(config, root);

	const TargetContribution& arm9 = graph.contribution(true);
	check(arm9.regionSources.empty(), "runtime code is not counted as main or overlay code");
	check(arm9.runtime.count("actors") == 1, "the runtime module is contributed");
	if (arm9.runtime.count("actors") == 1)
	{
		const RuntimeContribution& actors = arm9.runtime.at("actors");
		check(actors.sources.size() == 3, "the catch-all, a component and another module all add to it");
		check(actors.files == std::vector<std::string>({ "ncprt/actors.ncrt" }),
			"the declaring module says where it is written");
		check(actors.declaredBy == "gamma", "and is remembered as the one that did");
	}

	const BuildTarget target = resolveArm9(config, graph, root);
	check(target.runtimeRegions.size() == 1, "a module creates a runtime region the project never declared");
	if (target.runtimeRegions.size() == 1)
	{
		const BuildTarget::Region& region = target.runtimeRegions.front();
		check(region.runtimeName == "actors", "named as the module named it");
		check(region.destination.isRuntime(), "with the runtime destination");
		check(region.sources.size() == 3, "holding all of its code");
		check(region.files == std::vector<std::string>({ "ncprt/actors.ncrt" }), "written where the module said");
		check(contains(region.cppFlags, "-DMODULE_GAMMA"), "compiled with the target's flags");
		check(contains(region.cFlags, "-DNCP_RUNTIME_MODULE=actors")
			&& contains(region.cppFlags, "-DNCP_RUNTIME_MODULE=actors")
			&& contains(region.asmFlags, "-DNCP_RUNTIME_MODULE=actors"),
			"and told which module it is");
	}
	check(target.getMainRegion() == nullptr || target.getMainRegion()->sources.empty(),
		"none of it lands in the main binary");

	std::ostringstream out;
	writeDump(out, graph);
	const std::string text = out.str();
	check(contains(text, "\"runtime\": \"actors\""), "a component's runtime target reaches the dump");
	check(contains(text, "\"dest\": \"rt:actors\""), "the target's runtime modules reach the dump");
	check(contains(text, "\"declared-by\": \"gamma\""), "with the module that declared it");
	check(contains(text, "BossObject"), "next to what a generator needs from the component");
}

// The project has the last word on where an image goes, as it does on every
// other region; the module's code still lands in it.
static void testProjectRedirectsRuntimeModule(const fs::path& root)
{
	makeProject(root);
	makeRuntimeModules(root);
	write(root / "ncpatcher.yaml", R"YAML(version: 2
rom:
  dir: rom
  backup: backup
targets:
  arm9:
    build: build/arm9
    regions:
      - dest: main
        sources: []
      - dest: rt:actors
        output: out/actors.bin
modules:
  enabled: [gamma, delta]
)YAML");
	const config::ProjectConfig config = config::load(root / "ncpatcher.yaml", root, {});
	const ModuleGraph graph = resolveQuiet(config, root);
	const BuildTarget target = resolveArm9(config, graph, root);

	check(target.runtimeRegions.size() == 1, "the project's region and the module's are the same one");
	if (target.runtimeRegions.size() == 1)
	{
		const BuildTarget::Region& region = target.runtimeRegions.front();
		check(region.sources.size() == 3, "the module's code goes into the project's region");
		check(region.files.empty(), "the module's file gives way to the project's output");
		check(region.outputs.size() == 1, "which is kept");
		check(contains(region.cppFlags, "-DNCP_RUNTIME_MODULE=actors"), "and the region is told its module once");
		check(region.cppFlags.find("NCP_RUNTIME_MODULE") == region.cppFlags.rfind("NCP_RUNTIME_MODULE"),
			"not again for the module's code");
	}
}

static void testUndeclaredRuntimeModuleIsAnError(const fs::path& root)
{
	makeProject(root);
	makeRuntimeModules(root, false);
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [gamma, delta]\n");
	const ModuleGraph graph = resolveQuiet(config, root);

	const std::string error = errorFrom([&] { (void)resolveArm9(config, graph, root); });
	check(contains(error, "rt:actors"), "a runtime module written nowhere is named");
	check(contains(error, "runtime"), "and the module-side way to declare it is offered");
}

static void testTwoDeclarationsAreAnError(const fs::path& root)
{
	makeProject(root);
	makeRuntimeModules(root);
	write(root / "modules" / "delta" / "module.yaml", R"YAML(id: Delta
runtime:
  actors:
    file: ncprt/other.ncrt
components:
  - Extra:
      target: arm9(rt:actors)
      sources: "extra.cpp"
)YAML");
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [gamma, delta]\n");

	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "gamma") && contains(error, "delta"), "both declaring modules are named");
}

static void testRuntimeDeclarationNeedsAFile(const fs::path& root)
{
	makeProject(root);
	write(root / "modules" / "gamma" / "module.yaml", R"YAML(id: Gamma
runtime:
  actors: {}
)YAML");
	const config::ProjectConfig config = load(root, "modules:\n  enabled: [gamma]\n");

	const std::string error = errorFrom([&] { (void)resolveQuiet(config, root); });
	check(contains(error, "file"), "a runtime declaration without a file is refused");
}

// A component switched off takes its code out of the runtime module; one left
// with no code at all is not built, and so is not declared either.
static void testDisabledCodeLeavesNoRuntimeModule(const fs::path& root)
{
	makeProject(root);
	write(root / "modules" / "gamma" / "module.yaml", R"YAML(id: Gamma
runtime:
  actors:
    file: ncprt/actors.ncrt
components:
  - Boss:
      target: arm9(rt:actors)
      sources: "boss.cpp"
)YAML");
	write(root / "modules" / "gamma" / "boss.cpp", "\n");
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled:
    - gamma:
        components:
          Boss: false
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);
	check(graph.contribution(true).runtime.empty(), "nothing is contributed for a runtime module with no code");

	const BuildTarget target = resolveArm9(config, graph, root);
	check(target.runtimeRegions.empty(), "and no runtime region is created");
}

// The dump ---------------------------------------------------------------

static void testDumpCarriesUnknownKeys(const fs::path& root)
{
	makeProject(root);
	const config::ProjectConfig config = load(root, R"YAML(modules:
  enabled: [alpha, beta]
)YAML");
	const ModuleGraph graph = resolveQuiet(config, root);

	std::ostringstream out;
	writeDump(out, graph);
	const std::string text = out.str();

	check(contains(text, "\"schema\": \"ncpatcher.modules/1\""), "the dump names its schema");

	// The whole boundary in one assertion: NCPatcher has no idea what an
	// "object" is, and the generator downstream cannot work without them.
	check(contains(text, "SceneObject"), "an unknown component key survives into the dump");
	check(contains(text, "\"extra\""), "unknown keys are grouped under extra");

	// The same rule at module level. A generator declares whole-module things
	// there (level-data: is the motivating case) and rejecting them as
	// typos would make the boundary a fiction.
	check(contains(text, "level-data"), "an unknown module-level key survives into the dump");
	check(contains(text, "canFly"), "its contents are carried through verbatim");

	// nitrofs: is a known key, not extra, because NCPatcher acts on it. It is
	// still reported, since the whole point of the dump is that a consumer does
	// not have to re-read the module files.
	check(contains(text, "\"nitrofs\""), "a module's NitroFS tree reaches the dump");
	check(contains(text, "\"base-variant\": \"en\""), "with the layering it declared");

	check(contains(text, "data/scene.bin"), "a component's files are emitted untouched");
	check(contains(text, "\"requires\""), "requirements are emitted");
	check(contains(text, "\"line\""), "each component carries the line it was declared on");
}

int main()
{
	const fs::path root = fs::temp_directory_path() / "ncp_modules_test";
	fs::remove_all(root);

	testResolvesTheGraph(root / "graph");
	testFoldsIntoTheTarget(root / "fold");
	testPrunesOnlyEmptyAppendRegions(root / "prune");
	testProjectOverrides(root / "override");
	testLockedTargetRefusesOverride(root / "locked");
	testDuplicateComponentIsAnError(root / "dup");
	testTwoClaimantsIsAnError(root / "claim");
	testMissingModuleIsAnError(root / "missing");
	testOptionalModuleIsSkipped(root / "optional");
	testUnknownComponentOverrideIsAnError(root / "unknown");
	testDefineOverrideMustMatchADeclaredDefine(root / "define");
	testDisabledRequirementIsAnError(root / "requires");
	testInvalidIdIsAnError(root / "id");
	testUndeclaredRegionIsAnError(root / "undeclared");
	testCatalogSuppliesTheLimit(root / "catalog");
	testTargetOverridesTheCatalog(root / "catalog-override");
	testOverlayMissingFromCatalogIsAnError(root / "catalog-missing-entry");
	testMissingCatalogFileIsAnError(root / "catalog-missing-file");
	testDumpCarriesUnknownKeys(root / "dump");
	testParsesRuntimeTargets();
	testParsesAutoloadTargets();
	testCatalogSizesAutoloadBlocks(root / "catalog-autoload");
	testModuleCreatesRuntimeModule(root / "rt");
	testProjectRedirectsRuntimeModule(root / "rt-redirect");
	testUndeclaredRuntimeModuleIsAnError(root / "rt-undeclared");
	testTwoDeclarationsAreAnError(root / "rt-twice");
	testRuntimeDeclarationNeedsAFile(root / "rt-nofile");
	testDisabledCodeLeavesNoRuntimeModule(root / "rt-disabled");

	fs::remove_all(root);

	if (g_failures == 0)
	{
		std::cout << "modules_test: all checks passed\n";
		return 0;
	}
	std::cout << g_failures << " module test(s) failed.\n";
	return 1;
}
