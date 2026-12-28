// IotBinary.h - detects the target platform of an executable / shared library from its header
// (PE = Windows, ELF = Linux, Mach-O = macOS). Used for plugins and executable firmware.
#pragma once

#include <string>

namespace iot {

// Returns e.g. "windows-x64", "linux-arm64", "macos-universal", or "" when not a recognized binary.
inline std::string DetectBinaryPlatform(const std::string& d)
{
	auto u16 = [&](size_t o) -> unsigned {
		return o + 2 <= d.size() ? static_cast<unsigned>(static_cast<unsigned char>(d[o]) | (static_cast<unsigned char>(d[o + 1]) << 8)) : 0u;
	};
	auto u32 = [&](size_t o) -> unsigned { return o + 4 <= d.size() ? (u16(o) | (u16(o + 2) << 16)) : 0u; };
	if (d.size() > 0x40 && d[0] == 'M' && d[1] == 'Z') {
		size_t pe = u32(0x3C);
		if (pe + 6 <= d.size() && d.compare(pe, 4, std::string("PE\0\0", 4)) == 0) {
			switch (u16(pe + 4)) {
			case 0x8664: return "windows-x64";
			case 0x014C: return "windows-x86";
			case 0xAA64: return "windows-arm64";
			case 0x01C4: return "windows-arm";
			}
		}
		return std::string();
	}
	if (d.size() > 0x14 && d.compare(0, 4, "\x7F" "ELF") == 0) {
		switch (u16(0x12)) {
		case 0x3E: return "linux-x64";
		case 0x03: return "linux-x86";
		case 0xB7: return "linux-arm64";
		case 0x28: return "linux-arm";
		}
		return std::string();
	}
	if (d.size() > 8) {
		unsigned magic = u32(0);
		if (magic == 0xBEBAFECAu) return "macos-universal";   // CA FE BA BE (fat binary)
		if (magic == 0xFEEDFACFu) {
			switch (u32(4)) {
			case 0x01000007u: return "macos-x64";
			case 0x0100000Cu: return "macos-arm64";
			}
		}
	}
	return std::string();
}

// True if a binary built for 'binary' runs on 'host' (universal Mach-O runs on any macOS).
inline bool BinaryPlatformMatches(const std::string& binary, const std::string& host)
{
	if (binary.empty() || binary == "any" || binary == host) return true;
	return binary == "macos-universal" && host.rfind("macos-", 0) == 0;
}

} // namespace iot
