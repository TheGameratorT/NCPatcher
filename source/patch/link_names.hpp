#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "../config/destination.hpp"

namespace ncp::patch {

// The name a destination's memory region and output sections get in the
// linker script: "arm" for the main binary, "ov12", "al2", "itcm", "dtcm",
// and "rt" for a runtime module. The output sections are ".<name>.text" and
// ".<name>.bss", and a destination's hook bridges start at the symbol
// "ncp_autogendata_<name>", except the main binary's, which is plain
// "ncp_autogendata".
//
// The tracker reads these names back out of the linked ELF, so this file is
// the one place both directions are written.
[[nodiscard]] inline std::string linkName(Destination destination)
{
	return destination.isMain() ? std::string("arm") : destination.name();
}

// The inverse of linkName. Nothing for a name that is not one.
[[nodiscard]] inline std::optional<Destination> parseLinkName(std::string_view name)
{
	if (name == "arm")
		return Destination::main();
	if (name == "rt")
		return Destination::runtime();
	if (name == "itcm")
		return Destination::itcm();
	if (name == "dtcm")
		return Destination::dtcm();

	const bool overlay = name.starts_with("ov");
	if (!overlay && !name.starts_with("al"))
		return std::nullopt;

	const std::string_view digits = name.substr(2);
	if (digits.empty() || digits.size() > 9 || digits.find_first_not_of("0123456789") != std::string_view::npos)
		return std::nullopt;

	u32 index = 0;
	for (char c : digits)
		index = index * 10 + u32(c - '0');
	return overlay ? Destination::overlay(index) : Destination::autoload(index);
}

}
