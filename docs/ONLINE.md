# Online play

Two players, each on their own PC, over the internet or a local network. One **hosts** (player 1), the
other **joins** (player 2). Direct UDP link, no server.

## Playing

1. Both players install the same ReLayer-Online build from the same `fgtlayer.zip`.
2. **Host:** menu (`Tab` / `Esc`, or Back + Start) → **ONLINE** → **Host a game**. The game restarts and waits.
   Give the other player your address: the one shown on the page on the same network, your
   [public address](https://www.whatismyip.com/) over the internet.
3. **Joiner:** **ONLINE** → **Address to join** → `Enter`, type the host's address (`Ctrl+V` pastes; add `:port` if
   the host changed it), `Enter` → **Join a game**.
4. Both games restart from power-on and play together. Each player uses **their own** keyboard or controller
   (player 1's keys or controller 1, or player 2's: either works).

**Over the internet** the host's router must forward **UDP port 7700** (the `online_port` in `settings.ini`) to
the host's PC, and Windows Firewall must allow ReLayer (Windows asks the first time: tick *Private* and *Public*).
On the same network nothing is needed.

**Input delay** (ONLINE page, the host's is used): frames between pressing a button and the game seeing it.
3 (50 ms) is right up to about 60 ms of ping; raise it on a slower connection if the game stutters. The ONLINE
page shows the ping during a game.

**Pausing:** the pause menu pauses both games (the other player sees *The other player has paused the game*).
**Leaving:** ONLINE → **Leave the online game**, or quit; the other player is told and their game restarts offline.

While playing online the **GAME** page, the operator menu and *Restart game* are locked: both games must keep
the same settings. The joiner plays with the host's arcade settings, unlock / uncensored options and clock,
and its own `eeprom.bin` is left untouched.

From the command line (or a shortcut):

```
fgtlayer.exe --netplay-host [PORT] [--netplay-delay N]
fgtlayer.exe --netplay-join ADDRESS[:PORT]
```

## Linux et Steam Deck

Setup.exe est pour Windows. Sous Linux (ou dans un conteneur distrobox Ubuntu sur Steam Deck), on compile le jeu
soi-même puis on le lance avec Proton ou Wine. Une commande à la fois :

```bash
sudo apt install -y git cmake ninja-build python3-pip gcc-mingw-w64-i686
pip install --break-system-packages "splat64[mips]" spimdisasm rabbitizer pyyaml
git clone https://github.com/nnnns75/ReLayer-Online.git && cd ReLayer-Online
python3 tools/extract_rom.py /chemin/vers/fgtlayer.zip
python3 tools/gen_ovl_yaml.py
python3 -m splat split config/main.yaml
python3 -m splat split config/ovl.yaml
python3 tools/recomp/recomp.py
cmake -S . -B build/pc -G Ninja -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=i686-w64-mingw32-gcc
cmake --build build/pc
mkdir -p ~/Games/ReLayer && cp build/pc/fgtlayer.exe ~/Games/ReLayer/ && cp -r baserom ~/Games/ReLayer/
```

Puis, hors du conteneur : Steam → *Ajouter un jeu non-Steam* → `~/Games/ReLayer/fgtlayer.exe`, et dans ses
Propriétés → Compatibilité, forcer **Proton Experimental**. Ou en ligne de commande :

```bash
mkdir -p ~/Games/ReLayer/pfx
cd ~/Games/ReLayer && STEAM_COMPAT_DATA_PATH=$HOME/Games/ReLayer/pfx STEAM_COMPAT_CLIENT_INSTALL_PATH=$HOME/.steam/steam \
  "$HOME/.steam/steam/steamapps/common/Proton - Experimental/proton" run fgtlayer.exe
```

Le `.exe` compilé contient le programme du jeu traduit depuis votre ROM : ne le partagez pas, chacun compile le sien.

## Making the Windows installer

`.github/workflows/setup.yml` builds `ReLayer-Online-Setup.zip` on a GitHub Windows machine (no ROM involved):
**Actions → Build Setup → Run workflow**, then download it from the run's *Artifacts*. A pushed `v*` tag builds it
and attaches it to that tag's release. The workflow also compiles the online code and runs the protocol test.

## How it works

Delay-based lockstep (`port/pc/netplay.c`). The board is fully deterministic: the only things that come from
the PC are the controls (read by the sound/I-O CPU), the real-time clock and the EEPROM. So:

- **Before the game boots** the host checks the joiner has the same game files (a fingerprint of `prg.bin`,
  `banked.bin`, `main.bin`, `sound.bin`, `wave.bin`) and the same netplay build, then sends its EEPROM (2 KB),
  its *Unlock all characters* / *Uncensored* options, the input delay and its local time.
- **Clock:** both use the host's time, advancing exactly one second every 60 frames (`plat_local_time`).
- **Controls:** at every vblank (`plat_vblank`) each copy reads its own controls once and sends them; they are
  used `delay` frames later. Every packet repeats the controls the other side has not acknowledged, so a lost
  packet costs nothing but the next one. If the other player's controls for a frame are not there yet, the
  game waits (after 0.3 s it says so). For the whole frame the board sees the same latched controls
  (`plat_read_inputs`), however often it reads them.
- **Pacing:** the copy that is ahead sleeps a little so neither keeps waiting for the other.
- **Checking:** once a second both copies fingerprint main RAM (4 MB) at the same frame and compare. A
  difference is logged (`netplay: OUT OF STEP`) and shown once; it should never happen.
- **Ending:** a goodbye packet, or 10 s without news, ends the online game; the game restarts offline.

There is no rollback: Fighting Layer's machine (coroutines, sound CPU) has no save states. A late packet means
a short wait instead of a correction.

The log (`fgtlayer.log`) has `netplay:` lines: connection, waits, ping, memory checks.

## Testing

`tests/netplay_test.c` runs the protocol without the game: two copies of a small deterministic machine on one
PC, with pseudo-random controls, a pause, and optionally a bad connection. Both must end with the same memory.

```bash
cmake --build build/pc --target netplay_test
build/pc/netplay_test host 7711 &  build/pc/netplay_test join 127.0.0.1:7711
FGT_NET_SIM=40,20,10 build/pc/netplay_test ...      # 40 ms + up to 20 ms jitter, 10 % of packets lost
```

`FGT_NET_SIM` also works on the game itself. Two headless copies can play a scripted game against each other:

```bash
fgtlayer.exe --headless --frames 4000 --script tests/coin_start.txt --netplay-host 7700 &
fgtlayer.exe --headless --frames 4000 --netplay-join 127.0.0.1:7700
```

Both logs must end with `netplay: memory compared N times: always the same`.

Mods loaded with `FGT_FILE_DIR` are not part of the files check: both players need the same ones.
