#pragma once

#include "platform/adb.h"
#include "core/image_io.h"
#include <nlohmann/json.hpp>

namespace gfx {

// Retrieve locally owned stage artifacts and expose a compact description of their interface.
nlohmann::json SaveGlesProgramInspection(const AdbConnection& adb, const std::string& package,
    const std::string& remoteDirectory, const std::filesystem::path& session, const std::string& requestId,
    const std::string& identity, const nlohmann::json& sample, const std::string& textureSampler);

// Automatic UI readback: binary pipe with a hard cap and no temporary host files.
Image ReadGlesLiveThumbnail(const AdbConnection& adb, const std::string& package, const std::string& remoteDirectory,
    const std::string& identity, const nlohmann::json& sample, const std::string& sampler, nlohmann::json& receipt);

} // namespace gfx
