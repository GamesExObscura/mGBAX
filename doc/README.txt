mGBA Wireless Adapter - Windows build
====================================
2026-11-01 Pokemon pacing + GB/GBC online cable (protocol 5), test candidate

Extract into a new folder and run Windows-x64/mGBA-Wireless.exe. The package
includes the built-in private host, SDL2 controller input and source. No separate
server, online service, invitation program or controller driver is required.
Commercial ROMs, saves, BIOS and event distributions are not included.

POKEMON WIRELESS: EACH PC USES ONLY ITS OWN ROM/SAVE
Use this build on every PC. Load FireRed or LeafGreen and its save normally.
Open File > Multiplayer > Private Online Room. On the host,
choose "Pokemon Wireless" in Connection,
choose a player limit up to FIVE, and host with a TCP port and passphrase.
Share the reachable host IP, port and passphrase. Guests enter those details on Join. The host selects the connection for everyone.
No partner ROM, invitation, account or online service is required.

This mode runs ONE GBA on each PC. The adapter handles local status/SPI commands
locally and sends radio discovery, connection and game data over the room.
Players can join up to the room limit; the room does not wait for every seat.
Attach the room before entering the in-game wireless area. Use the Union Room
for registrations/trading/interactions, or Wireless Club Direct Corner. The
game itself still determines activity rules and how many can participate. A
five-player room does not make a two-player trade into a five-player trade.

Normal in-game saves are written directly to YOUR save. This mode has no
replicated checkpoints or rollback. Finish the activity and saving, and leave
the in-game wireless area before Leave Room. Losing a peer during a transfer
can produce the game's communication-error screen. Keep a save backup.
FireRed/LeafGreen Rev 1 are the tested targets; Emerald is accepted but is not
qualified by the FireRed/LeafGreen tests. Physical-PC/WAN testing remains open.
The online-only frame clock services incoming adapter data while waiting for
frames, avoiding an additional audio-pacing delay. Ordinary solo audio and
pacing are unchanged. Radio exchanges still depend on network delay. This mode does not guarantee
full-speed gameplay or provide rollback.

For the exact USA/Europe Rev 1 FireRed/LeafGreen images, a compatibility helper
also handles an asynchronous post-battle return barrier. It verifies the local
ROM's SHA256 and only re-enters that game's existing RFU synchronization routine
in volatile RAM when its connected peer is waiting at the same barrier. It does
not patch the ROM file, fabricate readiness flags or change save data. Other
ROM revisions and hacks do not receive these compatibility writes.

GB / GBC ONLINE LINK CABLE: LOAD ONLY YOUR OWN GAME AND SAVE
Use the same build on both PCs. Load your GB or GBC game normally, then open
File > Multiplayer > Private Online Room.
The host chooses GB Link Cable or GBC Link Cable, TWO players, TCP port and a
passphrase. Share the reachable host IP, port and passphrase with the guest.
Wait for preparation to finish before entering the in-game Link Game menu.
No partner-ROM file, invitation, account or separate server is required.

Matching ROMs automatically use buffered button inputs and the original local
GB cable driver. Each PC creates two GB machines from its own local ROM, using
the two starting states/saves exchanged in memory. Only your own verified save
is written to your file. The other save is never opened as a local file.
Different ROMs, including Red and Blue, automatically exchange serial data:
each PC runs one GB with its own ROM/save. These are normal in-game save writes;
serial mode has no rollback. Finish the transfer and saving before leaving.
The game still decides whether versions are compatible. Do not use fast-forward
during a link activity. A two-player link does not add a four-player GB adapter.

Mario Tennis matching-ROM play and Red/Blue cross-version trading are the test
targets. This does not qualify every GB/GBC title, Gen 2 trade or Time Capsule.
Tests use separate Windows processes on one PC with delayed TCP/TLS proxies;
physical two-PC, Ally and Internet/WAN qualification remains open.

EXISTING REPLICATED ROOMS (GBA LINK CABLE / GBA WIRELESS ADAPTER)
The redesigned engine supports two to FOUR cable players or two to FIVE wireless
players. The host selects the exact player count before starting. Every PC runs
all linked GBAs locally, using the existing local cable/RFU driver; buffered
button inputs cross the network instead of individual serial commands. Each PC
therefore needs enough CPU for the selected number of GBAs. The slowest device
can slow the group. This version uses buffered lockstep, without rollback.

For different games, each PC needs the distinct ROMs used by the group. Browse
can select several files. Each title is selected once and reused for all players
of that title. Three FireRed and two LeafGreen players need those TWO matching
ROM files on each PC, with FIVE independent machines and save states. You play
your own game/save; only your verified local save is written to disk. ROMs are
never transferred. Games still enforce their own compatibility/player limits.

The room window always uses the current connection engine (protocol 5). There
is no Current/Legacy selector. Use the same build on both PCs. GB/GBC online
cable uses the separate connections described above. Existing solo/local paths are retained.

WHAT THIS CORRECTION INCLUDES
- Cartridge-code menu checks use cached metadata, without interrupting a running
  core. The optional self-test records stages and has a 60-second timeout.
- Four/five-player state exchange, input streams, full-state verification and
  coordinated exit, rather than only increasing the displayed room limit.
- A delayed friend join no longer consumes the starting-state exchange deadline.
  Lobby membership generations discard setup traffic from a departed guest.
- Captured PSG phase is restored after online sound-register reconstruction.
  Full audio-state checks remain enabled; shared audio files are unchanged.
- SDL2 detection/mapping and Tools > Settings > Controllers are restored. Qt
  remains the audio backend. Handheld Companion's virtual controller must be
  visible to mGBA; actual Ally/HidHide visibility needs a physical-device test.
- The online identity remains valid while the original core is detached from
  the local player list. The adapter shortcut remains configurable.

REPLICATED ROOM SETUP: DIRECT IP, PORT AND PASSPHRASE
Load your own ROM and save normally in ONE game window on each PC. For different
games, use Browse above the Host/Join tabs to select the other titles locally.
Leave that field empty if everyone uses the same ROM.

Host:
1. File > Multiplayer > Private Online Room.
2. Host tab: choose GBA Link Cable or GBA Wireless Adapter, then player count.
3. Choose TCP port (8765 default) and a passphrase of 12-128 UTF-8 bytes.
4. Click Host Room. Share the reachable IP, port and passphrase. IP (LAN), Copy
   and Refresh show the host's local IPv4 addresses for friends on the same LAN.

Guests:
1. Choose any other required local ROMs with Browse.
2. Join tab: enter the host's IP/hostname, port and passphrase; click Join Room.
   The host chooses the device and room size for everyone.

Keep all games running. Wait for the status containing "replicated inputs" and
the frame buffer size before entering an in-game link area. The room starts
when the selected number of players have joined and their states are prepared.
Changing the group/device requires leaving and creating a new room. Active
hot-joining is not implemented. For two friends, select TWO players on the host.

Cable supports Mario Kart Super Circuit and ordinary cable trading/battles.
Wireless supports RFU games/features such as the Pokemon Union Room. Wireless
does not add support to cable-only games.

The session transfers starting machine/save snapshots, metadata, controller
inputs and state hashes over TLS. Hashes cover every machine, save, RTC and link
state every 120 frames. Only the local verified save is persisted. A mismatch
ends the session before unverified data is saved. Each other simulated machine
has a memory-only save and cannot overwrite that player's local files.

Finish the in-game activity/save first, then click Leave Room. Leaving verifies
a final checkpoint for the whole group and takes a few seconds. Forced loss or
divergence restores the last verified checkpoint; recent progress may be lost.
Close only dismisses the dialog. Leave before reset, changing games, loading
states or switching devices. Rewind, cheats, cartridge sensors/custom RTC and
active state loading are not qualified for online use.

Join 127.0.0.1 for separate processes on one PC, or the host's LAN IP on a LAN.
Internet hosting requires a reachable public IP/hostname, inbound firewall rule
and usually router forwarding for the chosen TCP port. The app does not change
router/firewall settings or provide NAT traversal/public-IP lookup. CGNAT can
prevent direct hosting. The passphrase authenticates guests; it does not hide
the host IP from them. No external service is involved.

Connections use TLS 1.2+, ephemeral Windows CNG host keys and PBKDF2-HMAC-SHA256
with certificate-bound, distinct host/client proofs. Use a long unique password.
The implementation has not received an independent security audit.

LOCAL PLAY, ADAPTER SHORTCUT AND FRONTENDS
Solo play starts in the existing cable mode. The redundant Wireless Adapter
toggle above Private Online Room has been removed. The online room's Connection
dropdown selects the online device.

For local wireless or a frontend launch, Ctrl+Shift+W attaches/removes the adapter
without unloading the game. Change it in Tools > Settings > Shortcuts > File >
Multiplayer > GBA Wireless Adapter. The saved binding updates existing windows
and works with an emulator window focused, including fullscreen. It is not a
Windows-wide shortcut. Clear its key field to disable it.

Attach wireless before entering the game's wireless area. Switching devices
interrupts active multiplayer. The local GB/GBC cable path is unchanged and its GBA
adapter shortcut is disabled.

Local FireRed + LeafGreen in separate windows:
1. Open FireRed and attach wireless with the shortcut.
2. File > Multiplayer > 2 Players. Pokemon games automatically enable Choose a
   Different Game for Each Window.
3. In the other window, File > Load ROM opens LeafGreen and its matching save.
4. Enter the Union Room in both games; configure separate player keys.

Choose a Different Game for Each Window disables shared-ROM loading when checked
and enables it when unchecked. It applies to startup and later loads. Same-ROM
copies may use .sa2/.sa3/.sa4 saves. Use Load ROM to change games; Replace ROM is
cartridge hot-swap and retains the old session/save context. The clean package
disables pausing on focus loss and minimize.

VALIDATION AND SOURCE
See TESTING.txt and diagnostics/pokemon-own-rom-2026-10-31.json for this build.
Older diagnostic summaries remain included as historical evidence.
Tests use separate native Windows processes, real TCP/TLS, injected network delay
and ONE physical PC. Physical two-PC and WAN qualification remain necessary.
Tested Pokemon and Mario Kart paths do not establish all-game compatibility.

This build uses software video, keyboard/SDL2 controller input and Qt Windows
audio. Shaders, ROM archives, recording, scripting and advanced PNG save states
remain omitted as in the preceding package; this patch removes no features. The ten bundled diagnostic ROMs are original code.

Close other copies before self-test.ps1; it restores settings afterward. Source
and build scripts are included. See source/doc/online-redesign.md and
source/doc/wireless-adapter.md. Build with VS 2022 C++, Windows SDK, CMake/Ninja
and Qt 6.7.3 MSVC: ./build.ps1 -Deploy. End users need only this package.
See THIRD_PARTY_NOTICES.txt, licenses/ and source/LICENSE.
