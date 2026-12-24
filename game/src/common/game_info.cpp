#include "app/app.h"

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Fable: The Lost Chapters",
    .short_title = L"Fable",
    .name = L"Fable",
    .log = "fable",
    .settings = "fable-settings.toml",
    .splash = L"splash",
    .missing = L"Put the game in the game folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "Fable"}},
    .options = {},
    .load = nullptr,
    .save = nullptr,
    .init = nullptr,
    .loaded = nullptr,
    .window = nullptr,
    .message = nullptr,
    .ui = nullptr,
    .pad = nullptr,
    .rumble = nullptr,
};
