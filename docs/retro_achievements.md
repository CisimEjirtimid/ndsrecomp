# RetroAchievements

A game's own set at [retroachievements.org](https://retroachievements.org),
earned on the player's account there, through their client library
[rcheevos](https://github.com/RetroAchievements/rcheevos)
(`third_party/rcheevos`, MIT). Windows only so far: the web client
(`ra_http.cpp`) is WinHTTP's.

## For the player

- **Log in** in the start window (RetroAchievements). The password is sent
  once and not kept; what is kept is the token the site answers with,
  encrypted for the Windows user, in `<data>/retroachievements.txt`. One
  account for every game and profile. Logging out deletes the file.
- **In the game**, a notice says how many are earned and tells each new one.
  The menu's RetroAchievements page lists those earned. The others stay
  hidden, as their names can give away the story.
- **Without a connection** the game goes on. What is earned meanwhile is sent
  once the connection is back, if the game is still open.
- **A chapter played again** earns nothing, as it may come from someone
  else's game.
- A game, or a version of it, that the site does not know says so on that
  page and is played as ever.

While logged in, the site is told the game (by its hash), when it is played,
what is earned, and the name and version of this build.

## For a title

```
-DNDS_RA_CLIENT_NAME=NameOfThePort     # letters, digits, hyphens; empty: off
-DNDS_RA_CLIENT_VERSION=1.0.0
```

The name is the first part of the User-Agent on every request
(`Name/1.0.0 (Windows 10.0) rcheevos/12.5`), by which the site knows each
port. Choose one and keep it. There is no default: two ports under one name
could not be told apart. The runner takes the account with
`--retroachievements FILE`; the start window passes it once someone is
logged in. A session started with `--load-state` has none, so tests and
captured scenes never earn anything.

## The site's rules for ports

Read before changing any of this: what RetroAchievements asks of standalone
ports is in their documentation. What it means here:

- Casual mode only, set as the client is created and never changed.
  No leaderboards.
- The set as it is on the site, found by the hash of the player's own ROM.
  No game's number is written into the code.
- One User-Agent, the same on every request, its own for each port.
- The password goes into the login and nowhere else.
- A bug of the port is not for the site's tickets.

## Memory

The site's map of the DS is the 4 MB of main memory from 0, then the 16 KB
data TCM at `0x1000000`. It is read once per frame, between frames.

## Testing

`retro_achievements_test` runs the client against `tests/ra_server.py`, a
stand-in for the site with achievements of its own, and checks the requests
against the rules above. It never reaches the real site. For a window:

```
python runner/tests/ra_server.py --serve 19899     # login: player / secret
set NDS_RA_HOST=http://127.0.0.1:19899             # then start nds_start
```

`NDS_RA_HOST` is taken only for an address on this machine, as logins go
there.
