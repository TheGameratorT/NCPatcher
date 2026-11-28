#pragma once

#include <compare>
#include <cstddef>
#include <functional>
#include <string>

#include "../utils/types.hpp"

// Where a region's code is placed: the main binary, an overlay, a block of the
// binary's autoload list, or a runtime module.
//
// The kind is part of the value, so a check for "the main binary" is a call to
// isMain() rather than a comparison against a number that happens to mean it.
//
// Itcm and Dtcm name an autoload block by what it is rather than by its place
// in the list. The configuration cannot tell which entry that is without the
// ROM, so they stay their own kinds until the patcher reads the binary.
class Destination
{
public:
	enum class Kind : u8
	{
		Main,
		Overlay,
		Autoload,
		Itcm,
		Dtcm,
		Runtime
	};

	constexpr Destination() = default;

	[[nodiscard]] static constexpr Destination main() { return { Kind::Main, 0 }; }
	[[nodiscard]] static constexpr Destination overlay(u32 id) { return { Kind::Overlay, id }; }
	[[nodiscard]] static constexpr Destination autoload(u32 index) { return { Kind::Autoload, index }; }
	[[nodiscard]] static constexpr Destination itcm() { return { Kind::Itcm, 0 }; }
	[[nodiscard]] static constexpr Destination dtcm() { return { Kind::Dtcm, 0 }; }
	[[nodiscard]] static constexpr Destination runtime() { return { Kind::Runtime, 0 }; }

	[[nodiscard]] constexpr Kind kind() const { return m_kind; }

	// The overlay id or the autoload list index. Zero for the other kinds.
	[[nodiscard]] constexpr u32 index() const { return m_index; }

	[[nodiscard]] constexpr bool isMain() const { return m_kind == Kind::Main; }
	[[nodiscard]] constexpr bool isOverlay() const { return m_kind == Kind::Overlay; }
	[[nodiscard]] constexpr bool isRuntime() const { return m_kind == Kind::Runtime; }

	// True for every kind that names a block of the autoload list.
	[[nodiscard]] constexpr bool isAutoload() const
	{
		return m_kind == Kind::Autoload || m_kind == Kind::Itcm || m_kind == Kind::Dtcm;
	}

	// The spelling a region's `dest` uses: "main", "ov12", "al2", "itcm",
	// "dtcm". A runtime module is "rt", without its name, which the region
	// carries on its own.
	[[nodiscard]] std::string name() const
	{
		switch (m_kind)
		{
		case Kind::Main:     return "main";
		case Kind::Overlay:  return "ov" + std::to_string(m_index);
		case Kind::Autoload: return "al" + std::to_string(m_index);
		case Kind::Itcm:     return "itcm";
		case Kind::Dtcm:     return "dtcm";
		case Kind::Runtime:  return "rt";
		}
		return {};
	}

	// Main first, then the overlays by id, then the autoload blocks: the order
	// a sorted container visits them in.
	constexpr auto operator<=>(const Destination&) const = default;

private:
	constexpr Destination(Kind kind, u32 index) : m_kind(kind), m_index(index) {}

	Kind m_kind = Kind::Main;
	u32 m_index = 0;
};

template<>
struct std::hash<Destination>
{
	std::size_t operator()(const Destination& destination) const noexcept
	{
		// Six kinds fit in the low three bits.
		return std::size_t(destination.index()) * 8 + std::size_t(destination.kind());
	}
};
