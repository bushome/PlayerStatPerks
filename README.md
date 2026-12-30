```
______ _
| ___ \ |
| |_/ / | __ _ _   _  ___ _ __
|  __/| |/ _` | | | |/ _ \ '__|
| |   | | (_| | |_| |  __/ |
\_|   |_|\__,_|\__, |\___|_|
                __/ |
               |___/
 _____ _        _
/  ___| |      | |
\ `--.| |_ __ _| |_
 `--. \ __/ _` | __|
/\__/ / || (_| | |_                                   /\
\____/ \__\__,_|\__|              ___                /  \
______          _                |   |        ___   /_  _\
| ___ \        | |            ___|   |  ___  |   |    ||
| |_/ /___ _ __| | __ ___    |   |   | |   | |   |  _ || _
|  __// _ \ '__| |/ // __|   |   |   | |   | |   |  \ || /
| |  |  __/ |  |   < \__ \   |   |   | |   | |   |   \  /
\_|   \___|_|  |_|\_\|___/   |___|___| |___| |___|    \/
```

Server plugin that sets player base stats and per-level stat gains by Permissions group. Groups can be
permanent, tribe or timed groups; a timed group's perks start and stop on their own.

**Status: complete** Both versions are tested and running in production.

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API (submodule) |
|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` |
| [`ASE`](ASE/README.md) | ARK: Survival Evolved | [AseApi, Aquatica build](https://github.com/bushome/AseApi-Aquatica) at `ASE/extern/AseApi` |

Each folder is a self-contained Visual Studio solution. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/PlayerStatPerks.git
```

or, in an existing clone:

```
git submodule update --init --recursive
```

The perk logic (`src/PerkLogic.h`), the tests and the configs are the same in both folders; only
`src/Main.cpp`, `src/PermissionsApi.h` and the project files differ by API. One
behavioural difference: the ASA Permissions plugin reports group changes, so a newly added group applies
within a couple of seconds there; the ASE config instead re-reads groups on every poll for the same result. Build and install steps
are in each folder's README.

## Version 1.4

[Download](https://github.com/bushome/PlayerStatPerks/releases/tag/v1.4). ASA and ASE. Existing configs and databases keep working.

- Negative base stats and numbers in quotes are reported and ignored.
- A player whose groups Permissions has not loaded yet waits for them (up to 60 seconds) instead of getting `Default` stats.
- An error for one player no longer keeps the others from being updated.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
