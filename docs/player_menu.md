# Player menu, controls and savestates

The menu a player opens with Esc (or the pad's Back button), the controls it
rebinds, and what a title adds to both.

## Settings

`--runtime-settings-path FILE` keeps the player's choices as `key=value`
lines. A saved choice outranks `game.toml`; a command line flag outranks
both for that run. Besides the display and sound settings:

| key | value |
|---|---|
| `window` | `WxH` or `max`, written when the window closes (not in fullscreen) |
| `autosave` | `off`, `closing` (only when the window closes) or minutes of play (5 by default) |
| `pad_symbols` | `auto` (by the controller in use), `xbox`, `playstation` or `nintendo`: how pad buttons are drawn |
| `bind.<action>` | that action's keys and buttons, as below |
| `plugin.<key>` | a title plugin's own option |

## Controls

Every action has two keys and two pad buttons, written `key|key|pad|pad`:
SDL key names, then pad names (`a`, `b`, `x`, `y`, `back`, `start`,
`leftshoulder`, `rightshoulder`, `lefttrigger`, `righttrigger`,
`leftstick`, `rightstick`, `dpup`, `dpdown`, `dpleft`, `dpright`, and stick
directions such as `righty+`). A key does one thing per section of the
Controls page; giving it to another action there takes it from the first.

A title sets its first bindings for the DS buttons in `game.toml`:

```toml
[controls]
up = "Up|W|dpup|"
a = "Return|Z|a|"
```

Pad buttons are bound by their place (`a` is the lower one, which a Nintendo
pad prints B on) and shown as the pad in use prints them, drawn by
`pad_symbols.cpp`. Every pad connected works; the last one touched is the
player's.

The runner's own actions: `menu` (Back), `pointer_click` (A, right trigger),
`pointer` (right stick pressed), `blow` (M, held), `lid` (End, held),
`screenshot` (Insert) and `turbo` (Tab, held, where the title allows it).
Esc, Alt+Enter and F1 to F12 are fixed.

Screenshots are the window as shown, written to `--screenshot-dir`, or
`screenshots` beside the settings file.

## Savestates

`--savestate-dir DIR` turns them on, in a folder per ROM. F1 to F12 load a
slot, Shift with them saves; the menu's pages show each slot with its
picture, time and the title plugin's words for the moment. The moment before
the last load is kept too, to undo it.

With a title plugin that says where the player is (`describe`), the runner
autosaves: every so many minutes of play, on arriving in a new place (once
settled, at most every two minutes) and when the window closes; never on the
title screen, in the menu, or without input since the last one. The machine
is copied between two frames (about 8 ms) and written by a thread of its
own, aside and then swapped in, so a crash never leaves half a file. The
autosave before the current one is kept as `auto-previous` ("Earlier
autosave"). `--continue` starts from the newest that loads, `--continue-from
FILE` from any state, which the start window uses for its Savestates page.

A state without a picture (an older build's, or a file put there by hand)
gets one, and its words, soon after it is first loaded.

### Chapters

A title plugin that says where its chapters start (`keep_chapter`) gets a
Chapters page: each start is kept as `chapter-NN`, written like an autosave,
and opens from there. As the autosave then follows the replay, the player's
own place is kept first (`return`; from the title screen, a copy of the
autosave) and leads the page while a replay goes on, also in later sessions
(`replay=1` in a state's label). A replay replaces no chapter's start and
never `return`; once it passes the last chapter kept, it is the player's
game. `NdsChapterReplay` in `savestate_slots.h` holds these rules.

The player's loads (keys, menu, `--continue`, `--continue-from`) take states of other builds as
long as their sections still fit; `--load-state` and the debug server want
the exact build.

## What a title plugin adds

All in `runner/plugin_api/nds_title_plugin.h`:

- `options`, `get_option`, `set_option`: choices of its own in the menu.
- `actions`: things the player can do besides the DS buttons, rebound on the
  same page; `NdsTitleInput.actions` says which are held.
- `describe`: the moment in the player's words, for a state's label.
- `NdsTitleInput.pad_pointer`: set each frame when the moment is played with
  the stylus; a pad then moves a pointer over the window. With
  `NDS_POINTER_BOTH_STICKS` the D-pad moves it too, slower;
  `NDS_POINTER_ON_DEMAND` shows it only once the right stick moves, until the
  D-pad or left stick is used or five seconds pass.
- `NdsTitleHost.keep_moment`, `go_back`: moments of the running game kept in
  memory, for steps back of the player's (a line of dialogue). A copy takes
  about 3 ms, going back about 25; the latest 40 are held, sharing the pages
  that did not change (some 2 MB each). The save file stays as it is, and
  `NdsTitleInput.restored` says the game was put elsewhere, by this or by a
  savestate, which forgets them all. `NDS_DEBUG_MOMENTS=1` logs each.
- `achievement`: the lines of an Achievements page (title, what for, when it
  was earned, progress), asked for as the menu opens. The plugin keeps them.
  RetroAchievements have a page of their own (`retro_achievements.md`).
- `NdsTitleHost.keep_chapter` (with `chapters` set): the game is at the start
  of a chapter, to be kept for the Chapters page; its picture later.
- `NdsTitleHost.notify`: a notice of two lines over the game for five
  seconds, one after the other.
- `NdsTitleHost.action_label`, `control_label`: what to press, for a hint,
  following the keyboard or pad in use.
- `NdsTitleHost.pad_symbol` (`NDS_HOST_HAS_PAD_SYMBOLS`): the picture of a pad
  button from such a label, in the player's style, to draw in a hint.

The menu, its hints and the start window are set in Lato (SIL Open Font
License 1.1), copied to `fonts/` beside the runner with its notice.
