# 06 — The developer loop: which tool when, and before a pull request

One page for people and agents: the tools this repository has for building, running, debugging, measuring and checking a change, when to use which, and what a pull request needs. It links to where each tool is described instead of repeating it. Game files, keys, builds and runs stay outside the repository ([AGENTS.md](../../AGENTS.md)).

## 1. Build and run on Asahi

| Step | Tool |
|---|---|
| Prepare a game | `python3 scripts/build_asahi_from_nsp.py <source> -k <prod.keys>` |
| Build and test a profile | `GAME=<id> scripts/build_asahi.sh` |
| Build and test the platform libraries and launcher | `scripts/build_asahi.sh` |
| Rebuild several profile runtimes | `scripts/build_asahi_games.sh <id> ...` |

See [Building](../BUILDING.md) for native dependencies, shader caches and the
launcher. Follow the [porting checklist](README.md#checklist-for-a-new-title)
for a new title.

## 2. When something is wrong

1. Search the [symptom index](symptoms.md) for the `[RED]` line, abort text or visual symptom.
2. Follow [Troubleshooting](../TROUBLESHOOTING.md) and the [subsystem references](../reference/README.md). For graphics, start with [Graphics](../GRAPHICS.md).
3. Use `DM_KEYS` to replay the same inputs on each run. Keep logs and captures in the game's work folder.
4. For fixed instruction addresses, use `dm/tools/nso_fnmap.py`, `nso_syms.py` and disassembly to verify each build independently. See [the rewriter reference](../reference/rewriter.md).

## 3. Measuring

`python3 scripts/bench.py <id>_build --route <name>` runs a route from the
profile's `bench.tsv`. Use `--window START SECONDS --keys '<DM_KEYS input>'`
for a custom route. Use `--variant` to compare host binaries or shader caches,
`--pipeline-cache` to seed each run with the same Vulkan cache, and `--headless`
to measure rendering without window presentation. Each run copies the same
starting save into its own scratch directory. Results include FPS, frame-time
percentiles and any recorded GPU or presentation timings.

## 4. Checking a change across games

Run CTest and the Python tool suite. Use the affected games' profile notes to
choose routes that exercise the changed subsystem on Honeykrisp. Include the
tested game builds, hardware, driver, route and settings with performance
results.

## 5. Usage manifests

`dm/games/<id>/usage.tsv` records shader and runtime features observed for a
profile. [The impact rules](../../dm/tools/impact_map.tsv) associate source
changes with those features. A profile without a manifest requires independent
validation.

## 6. Continuous integration

The [CI workflow](../../.github/workflows/ci.yml) builds the Asahi platform and a
profile runtime, runs the Python tool suite and packages Fedora RPMs. It uses
Mesa lavapipe for Vulkan tests. Run hardware-specific checks on Asahi.

## 7. Before you open a pull request

- Run `python3 -m pytest dm/tools/tests -q`. After changing a subsystem reference, regenerate the symptom index with `python3 dm/tools/docs_symptoms.py`.
- After changing the shader chain, regenerate its header and rebuild the affected shader library and host. Follow the chain procedure in [AGENTS.md](../../AGENTS.md).
- For runtime changes, run `GAME=<id> scripts/build_asahi.sh`. Also run a real game on Asahi when changing graphics, memory, threading, audio or input.
- Record game-specific findings and validation in the profile's note.

## 8. Commit messages

A commit on `main` is read as one line in `git log --oneline` and GitHub's commit list, so that line says where the change lands and what it does, in the form most systems projects use (Linux, Git, Go, QEMU, Wine), and the full account goes below it:

```
host/movie: keep inputs sent after end of stream unread (PR #1938)

A movie decoder keeps input buffers sent after end of stream instead of decoding them, as ACodec does: … (the symptom, the cause, the change, what was checked and what was not)

Co-authored-by: …
```

- **The first line** is `area/component: summary` (the component is optional), at most 72 characters, without a full stop; the summary starts lowercase unless its first word is a name. A pull request's title takes the same form.
- **The area** is one name from the table: where the change lands, that is where the cause was fixed. The tests, reference entries and regenerated files that go with it do not count, and a commit that holds two independent changes is two commits. The names are the labels `dm/tools/pr_areas.py` gives pull requests (`COMMIT_AREAS`), so a commit and its pull request share one vocabulary; a new part of nxnative gets its row in `AREAS` and here (`test_pr_areas` compares the two).

  | Area | What changed |
  |---|---|
  | `host` | The Horizon host: SVCs, services, threads, memory, input (`dm/host`) |
  | `nvn` | NVN on Metal and the graphics tests (`dm/gfx/nvn`, `dm/gfx/tests`) |
  | `vulkan` | Vulkan on Metal (`dm/gfx/vk`) |
  | `opengl` | NVIDIA's desktop OpenGL on Metal (`dm/gfx/gl`) |
  | `textures` | Texture layouts and formats (`dm/gfx/tex`) |
  | `chain` | The shader chain (`DMSH_CHAIN`'s files; the `shader chain` label): every game's shaders are rebuilt |
  | `rewriter` | The NSO rewriter and per-build patches (`patch_nso.py`, `sdk_patches.py`, a profile's `patches.py`) |
  | `packing` | The NSP script, extraction, the shader split, the packers |
  | `mac` | The Mac front end and app (`dm/mac`, `front_mac.m`) |
  | `tools` | Tools and scripts (`dm/tools`, `scripts`) |
  | `docs` | Documentation, when the commit is nothing else |
  | `ci` | Continuous integration and repository settings (`.github`) |
  | `game` | One game's profile or note (`dm/games/<id>/`); the summary opens with the game's name from the [games table](../../dm/games/README.md#games), a long one without its series (`game: Tears of the Kingdom …`) |

- **The component** comes from the code, never from a list: the service's file in the host (`hle_movie.c`: `host/movie`), the tool (`tools/regress`), the NVN object or step (`nvn/present`). When unsure, use what `git log --no-merges -- <files>` already shows.
- **A general fix found on one game** takes the area where it lands and names the game in the body; `game` is for a change only that game sees.
- **No kind prefix** (`fix:`, `feat:`, `ADD:`): the summary's verb says what kind of change it is, and the body says whether it fixes the cause or works around it.
- **The body**, after a blank line, is as long as it needs. Lines of their own at the end: `Front-ends:` ([Following main](../frontends.md#following-main)), `Fixes #N` only when the push should close the issue, `Co-authored-by:`. A pull request taken in is named as `PR #N` in the first line or the body, where `dm/tools/triage_report.py` finds it.
