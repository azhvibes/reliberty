// The self-extracting reliberty-builder.exe of a release (RELIBERTY_BUILDER_PACKED; docs/builder.md
// "Releases"): the engine bundle it carries as a resource (a zstd-compressed ustar archive, made
// by container-build.sh) is unpacked once into %LOCALAPPDATA%\reliberty\builder\<id>, where <id>
// is the start of the archive's SHA-1, and used from there.
#pragma once

#include <filesystem>
#include <string>

namespace Payload
{
    // The unpacked bundle; unpacks it first unless an earlier start did. Empty, with error set,
    // when that fails.
    std::filesystem::path Extract(std::string& error);
}
