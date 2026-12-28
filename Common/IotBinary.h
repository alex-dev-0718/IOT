// IotBinary.h - detects the target platform of an executable / shared library from its header
// (PE = Windows, ELF = Linux, Mach-O = macOS). Used for plugins and executable firmware.
#pragma once

#include <string>

namespace iot {

// Inspects the file header of a binary and reports which OS/CPU it was built for.
//   d : the complete file contents (or at least the first few KB) as raw bytes.
// Returns e.g. "windows-x64", "linux-arm64", "macos-universal", or "" when not a recognized binary
// (scripts, data files, unsupported CPU types). Pure function: no I/O, safe on truncated input.
inline std::string DetectBinaryPlatform(const std::string& d)
{
	// Little-endian 16-bit read at offset o; returns 0 instead of reading past the end of d.
	auto u16 = [&](size_t o) -> unsigned {
		return o + 2 <= d.size() ? static_cast<unsigned>(static_cast<unsigned char>(d[o]) | (static_cast<unsigned char>(d[o + 1]) << 8)) : 0u;
	};
	// Little-endian 32-bit read at offset o (built from two u16 reads); 0 when out of range.
	auto u32 = [&](size_t o) -> unsigned { return o + 4 <= d.size() ? (u16(o) | (u16(o + 2) << 16)) : 0u; };
	// Windows PE: DOS header starts with "MZ"; the 32-bit value at 0x3C is the offset of the
	// "PE\0\0" signature, followed by the COFF header whose first field is the Machine type.
	if (d.size() > 0x40 && d[0] == 'M' && d[1] == 'Z') {
		size_t pe = u32(0x3C);   // file offset of the PE signature
		if (pe + 6 <= d.size() && d.compare(pe, 4, std::string("PE\0\0", 4)) == 0) {
			switch (u16(pe + 4)) {
			case 0x8664: return "windows-x64";     // IMAGE_FILE_MACHINE_AMD64
			case 0x014C: return "windows-x86";     // IMAGE_FILE_MACHINE_I386
			case 0xAA64: return "windows-arm64";   // IMAGE_FILE_MACHINE_ARM64
			case 0x01C4: return "windows-arm";     // IMAGE_FILE_MACHINE_ARMNT (Thumb-2)
			}
		}
		return std::string();
	}
	// ELF: magic 7F 'E' 'L' 'F'; e_machine is the 16-bit field at offset 0x12 (read as little-endian,
	// which covers all supported targets). Every ELF is reported as Linux.
	if (d.size() > 0x14 && d.compare(0, 4, "\x7F" "ELF") == 0) {
		switch (u16(0x12)) {
		case 0x3E: return "linux-x64";     // EM_X86_64
		case 0x03: return "linux-x86";     // EM_386
		case 0xB7: return "linux-arm64";   // EM_AARCH64
		case 0x28: return "linux-arm";     // EM_ARM
		}
		return std::string();
	}
	// Mach-O: the magic is read little-endian, so the values below are the byte-swapped on-disk forms.
	if (d.size() > 8) {
		unsigned magic = u32(0);   // first 4 bytes as a little-endian integer
		if (magic == 0xBEBAFECAu) return "macos-universal";   // CA FE BA BE (fat binary)
		if (magic == 0xFEEDFACFu) {                             // MH_MAGIC_64 (64-bit, little-endian)
			switch (u32(4)) {                                    // cputype field
			case 0x01000007u: return "macos-x64";                // CPU_TYPE_X86_64
			case 0x0100000Cu: return "macos-arm64";              // CPU_TYPE_ARM64
			}
		}
	}
	return std::string();
}

// True if a binary built for 'binary' runs on 'host' (universal Mach-O runs on any macOS).
//   binary : platform string from DetectBinaryPlatform() or a manifest; "" or "any" means platform-neutral.
//   host   : platform string of the running device, e.g. "linux-arm64".
// No emulation is assumed (an x86 binary does not match an x64 host).
inline bool BinaryPlatformMatches(const std::string& binary, const std::string& host)
{
	if (binary.empty() || binary == "any" || binary == host) return true;
	return binary == "macos-universal" && host.rfind("macos-", 0) == 0;
}

} // namespace iot
