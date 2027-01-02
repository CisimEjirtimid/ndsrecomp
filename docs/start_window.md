# Start window

`nds_start` (`launcher/start/`) is a small window a title can open before
the game: it checks the player's own files, keeps the save safe, and starts
`nds_runner` with the right arguments. It emulates nothing and reads only
its config. SDL3 builds only.

## For the player

- **Continue** starts from the last autosave, made while playing and when the
  game is closed;
  **Start from the title** boots normally.
- **Savestates**: every state kept, by chapter, each with its picture, place
  and time, to start from. The autosave is kept as "Before loading" first. Page
  Up and Down (a pad's shoulder buttons) go through a long list.
- **Save file**: import a save from another program (raw, DeSmuME's `.dsv`,
  or padded to a larger flash card size), copy the one in use, or bring back
  a backup. The save is copied to `<data>/backups/` before every start and
  before every change to it, unless the newest copy is the same. The last
  30 are kept.
- **Profile**: playthroughs side by side. Each has its own save, backups and
  savestates; the settings are shared. A new one starts from nothing or as a
  copy of the one in use. Deleting one moves its folder to
  `<data>/profiles/deleted/`. The files there were before are the first
  profile's and stay where they are; the others are in
  `<data>/profiles/<number>/`, each with its name in `name.txt`.
- **Files and folders**: the game, both BIOS dumps and the firmware, each with
  what is wrong with it. Choose one, or drop files anywhere on the window:
  which file it is follows from its contents. "Saves and settings" keeps all
  the player's files in another folder: they are copied there, the old ones
  stay; a folder that has some already is used as it is. `moved-to.txt` in the
  first folder says where they are; when that folder is gone the window says so
  rather than start with nothing.
- The first time, and until the files are there, only what is missing is
  shown, with **Choose a folder**: it and the folders in it (four deep) are
  searched for all the games' files. What there is nothing to do with yet
  (Continue, Savestates, Profile, Save file) is left out.
- **RetroAchievements**, in a build with a name for them: log in to earn the
  site's achievements (`retro_achievements.md`).
- When the game stops with an error, the window comes back with the reason
  and the log. When it closes normally, so does the window.

Keyboard, mouse and a gamepad all work (its buttons drawn as the pad prints
them). Choices are kept in
`<data>/start.txt`.

## For a title

Build `nds_start` with the runner; `-DNDS_START_CONFIG=<file>` is the config
a double click opens (an argument names another one). On MinGW it is linked
statically, so it starts without MinGW on `PATH`.

Paths in the config are relative to the config's folder.

```toml
title = "Name of the game"

[game]
sha1 = "..."        # the one ROM this build plays
code = "ABCE"       # its game code, for a clearer message on a wrong ROM

[paths]
runner = "nds_runner.exe"
data = "data"       # the save, its backups, start.txt
states = "states"   # savestates, inside data
work = "logs"       # the runner's working directory and a log per session
make_dirs = []      # folders to create before starting
path = []           # folders added to PATH (a MinGW build has its DLLs beside it)

[save]
name = "game.sav"
size = 262144       # 0 or absent: any size
magic = "ABCD"      # a save's first bytes, when they are fixed

[profiles]
text = ""           # what the profiles page says is each one's own

[library]           # savestates from elsewhere, e.g. of a test run
folder = ""         # .nss or .state files; nothing there: not offered
text = ""           # over a list with some of them
mark = "played apart"  # said of each
env = {}            # as an option's, for a game started from one of them

[defaults]          # where the files are until the player chooses, if they are
folders = []        # or folders to search for them
game = ""
bios9 = ""
bios7 = ""
firmware = ""

[[option]]          # any number; more arguments and environment
if_exists = "textures"   # only when this is there; {path} is its full path
args = ["--texture-pack", "{path}"]
env = { NAME = "{path}" }
```

A state's words (the title plugin's) up to a ` · ` are the chapter it is listed
under. A game started from one of the library's is played apart: its
`{profile}` is `<data>/library/`, with a copy of the save, and
RetroAchievements are off. What is kept while playing so is listed with the
library's, marked as they are.

A file `start.local.toml` beside `start.toml` is read over it: its values
replace the config's, its `[[option]]`s come after them. What only one PC has
(a data folder elsewhere, a library) goes there, and is best ignored by git.

`args`, `env` and `if_exists` also take `{root}` (the config's folder),
`{data}`, `{profile}` (the folder of the profile in use) and `{time}`
(`20261225-182200`). A file the title keeps per playthrough is written as
`"{profile}/name"`: that is also what a copy of a profile takes along. The files, `--save-path`,
`--savestate-dir`, `--continue` and `--continue-from` are passed by the window itself.

## Several games

One window can start several games. Its config lists theirs, each a config as
above:

```toml
title = "Both games"
games = ["../one/start.toml", "../two/start.toml"]

[paths]
runner = "build/nds_runner.exe"   # plays them all, in place of each one's own
data = "data"                     # last-game.txt, the game played last
```

It asks which game the first time, then opens on the one played last, with
"Change game" in the list. Every game keeps its own save, profiles,
savestates and settings, so no two may have the same `data` folder. The BIOS
and firmware files chosen for one are taken for the others, and a game file
dropped on the window goes to the game it belongs to.

A runner for several games is configured with parallel lists,
`NDS_TITLE_BANK_DIRS` and `NDS_TITLE_ROM_SHA1S`, and `NDS_TITLE_PLUGIN_DIRS`
for their plugins (`runner/CMakeLists.txt`); the game file decides which are
used.

Tested by `runner/tests/start_files_test.cpp` (all of it but the window).
