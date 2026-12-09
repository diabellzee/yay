#pragma once
#include "json_config.h"
#include <string>

struct GameResult {
    int downscale_set   = 0;
    int logs_cleaned    = 0;
    int failed          = 0;
};

// Apply game mode config: per-package downscale via Android GameManager API,
// and periodic log cleanup (replace bind-mount with simple truncation).
// do_downscale / do_cleanup select which halves run: boot applies downscale
// only (log cleanup waits for credential-encrypted storage, see --cleanup).
GameResult apply_game_mode(const Json& cfg, bool do_downscale = true, bool do_cleanup = true);

// True only for "<allowed root>/<pkg>/<something>" with no "..": the package
// must be the first segment under /data/media/0/Android/{data,obb}/.
[[nodiscard]]
bool is_safe_purge_target(const std::string& path, const std::string& pkg);
