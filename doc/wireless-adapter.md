# Experimental Wireless Adapter

This fork implements an RFU serial peripheral and a shared local radio medium.
The radio is independent of mGBA's existing wired lockstep coordinator. The Qt
multiplayer controller installs one RFU driver per GBA when wireless mode is
selected, including the first window so adapter detection works before peers
arrive. Cable mode is the startup default. Wireless can be attached/removed with
a GBA game running, using its configurable window shortcut. The redundant menu
toggle was removed in the 2026-10-31 redesign.

## Files

- `include/mgba/internal/gba/sio/rfu.h`: driver, serial state, local room.
- `src/gba/sio/rfu.c`: original implementation of documented RFU behavior.
- `include/mgba/internal/gba/sio/net-cable.h`, `src/gba/sio/net-cable.c`: optional
  online cable driver. Existing local cable `lockstep.c` is unchanged.
- `src/gba/test/rfu.c`: protocol, hardware register, and CPU integration tests.
- `src/gba/test/rfu-probe.c`: optional headless game/save-copy reproduction helper.
- `src/gba/test/rfu-homebrew.c`, `cable-homebrew.c`, `cable-normal-homebrew.c`,
  `rfu-start.s`, `rfu-rom.ld`: original ARM diagnostics.
- `src/platform/qt/MultiplayerController.*`: selection and driver lifetime.
- `src/platform/qt/OnlineWireless.*`: built-in private TLS host and client.
- `src/platform/qt/GBAApp.*`: independent Pokémon game/save selection.
- `src/platform/qt/RfuGameTest.*`: optional private game-copy input replay.
- `src/platform/qt/Window.cpp`: multiplayer menu and minimal-build startup fix.
- `src/platform/qt/main.cpp`: optional frontend self test.

The original local base had a null central-widget access with SQLite disabled.
The window now installs its background before accessing the central widget.
Software-only/ZIP-free configurations also required guards around shader settings
and Vita forwarder support, plus narrowing the Windows epoxy requirement to
configurations that actually enable GL. No changes were made to the original tree.

## Implemented

Nintendo initialization exchange; SD reset; 32-bit SPI data and IRQ completion;
SI/SO ready acknowledgement; command headers, bounded arguments and responses;
adapter configuration/status; broadcast discovery; parent/child slots;
host-controlled payload transfer, byte packing, one pending packet per slot;
send/wait, timeout/data/disconnect notifications and external-clock ACK;
host close, client detach, reset, and cancellation of scheduled events.

Commands: 10–17, 19–21, 24–27, 30, 37, 3D (hex), with the documented gaps.
Unknown commands receive an error. Not every hardware restriction or invalid
command length is enforced. Retry settings are stored, but the in-process medium
does not simulate losses or retries. IDs are local session IDs.

Each emulation thread owns its serial parser/timing event. A room mutex protects
all shared radio fields. Radio sends update peer buffers only; an emulation thread
never schedules an event on another core. External-clock transfers poll pending
notifications in emulated time. Detach cancels callbacks before freeing drivers.

## Validation and limits

Run `rfu-tests` with the two diagnostic paths for the CPU tests. They boot two
independent GBA cores, execute original ARM code that uses the actual I/O registers,
discover and connect, and exchange counters. Frontend `--rfu-self-test HOST CLIENT`
opens two windows and verifies exchange on separate emulation threads.

FireRed and LeafGreen (USA, Europe, Rev 1) have been tested in separate native
Qt windows with independent ROM/save copies. Both trainers and registered offers
appear on both sides, and a trade completes, saves and returns to the Union Room.
Separate processes also pass discovery, registered-board checks and a saved
trade over TLS on loopback. Both games return to the Union Room. No commercial
ROM, save, private script or screenshot is bundled.

The 2026-10-17 fix handles the SDK's SIOCNT sequence `5000 -> 5080 -> 5081`:
START is armed with an external clock, then the clock changes to internal while
START stays asserted. The driver replaces the pending external wait with a
scheduled internal transfer. Dummy words before the first `494E` identification
word leave the initial zero response available. The hardware regression test
covers both details and was confirmed to fail with the earlier driver.

During adapter-clock notifications, the SDK's slave interrupt handler waits for
SI low, raises SO, waits for SI high, then lowers SO. Transfer completion now
uses SI low for external clock, retaining SI high for internal clock. The former
SI-high-only completion stalled commercial trades in the event ACK state.

## Independent games and direct network rooms

**Optional legacy protocol 3 transport below:** the default protocol 5 replicated
backend supersedes these online sections. See [online-redesign.md](online-redesign.md)
and the package README/TESTING for current four/five-player setup and qualification. The
local RFU implementation described above remains unchanged.

Pokémon cartridge codes BPR/BPG/BPE/AXV/AXP automatically select independent game
loading in multiplayer windows. A manual toggle covers other trading games.
Other titles retain the existing shared-ROM frontend behavior. Normal per-window
loading replaces the whole controller/session, so the matching save is selected;
the existing Replace ROM hot-swap action does not serve that purpose.

OnlineWireless hosts one private room inside the emulator, with five total RFU
participants or four cable participants. The host's own game connects over loopback
using the same protocol. There is no public directory, account or external service.
Each participant runs one GBA core. Commands and adapter replies, rather than
ROMs/saves or raw serial timing edges, travel in bounded length-prefixed JSON.
An authoritative room executes the same C RFU protocol and forwards notifications.
SPI stays busy while a command reply is pending; its core yields without advancing
game timers. GPIO acknowledgements run locally. Reset acknowledgements discard
notifications from the old session on the ordered transport.

TLS 1.2 or later encrypts traffic. Protocol 3 uses PBKDF2-SHA256 (200,000 rounds,
32-byte random salt) to derive a passphrase verifier. Fresh 32-byte challenges
and distinct host/client HMAC-SHA256 proofs include the live TLS certificate's
SHA-256 hash. The client verifies the host before sending its own proof. No
passphrase is transmitted; no invitation or prior fingerprint is required.
This custom scheme is not an independently audited PAKE and should use a long,
unique passphrase. Native tests reject proof reflection, replay and certificate
relay. The Windows host generates an ephemeral RSA identity with CNG; no helper,
certificate-store install or disk private key is used. Frames, argument counts,
socket counts, request rates and write queues are bounded. Authentication and
idle clients time out. Direct-IP reachability is required; no NAT traversal or
external online service is provided.

Live reconfiguration interrupts all local cores before detaching their drivers.
It restores preferred IDs, claimed save slots and save-player metadata, cancels
old SIO events and clears the old START state. Cores, ROM/RAM and loaded saves
are retained. RFU and cable remain distinct devices; switching during a game
session breaks that connection. Use the game's menu to reconnect. The hotkey
is a saved Qt window shortcut, not a system-wide key. Host/Join selects the
device; showing the room dialog alone has no effect. Leave restores local RFU
or local cable as appropriate. Online rooms allow one local GBA core per process.

### Online cable

The optional driver supports multiplayer 16-bit and normal 8/32-bit serial
transfers. The parent starts a transfer; each child captures its data on its
own emulation thread. The server collects bounded words, distributes the result,
and waits for completion acknowledgements before starting the next transfer.
Each core schedules its own register update/IRQ after the calculated emulated
transfer time. It suspends emulated time while waiting for network responses.
The parent timestamps transfers using its wrapping scheduler clock and publishes
frame-sized checkpoints during idle periods. A child's first host event establishes
its relative clock origin. Children run only toward an already published host
timestamp, or through a completed transfer and its serial handler, then park.
This prevents guests from running ahead while replacing the old millisecond
round-trip barriers. Polling has 2048-cycle granularity. Completion acknowledgements
wait for the serial interrupt handler before allowing another latch. No GUI callback edits running
GBA registers. Missing peers cause a timeout/disconnect rather than permanent
waiting. Network latency can cause substantial slowdown; this does not reproduce
physical cable timing exactly. GB/GBC online cable is not implemented.
The barrier deadline uses a wrapping `mTimingCurrentTime` delta. The 64-bit
`globalCycles` counter is not advanced by GBA builds without ENABLE_DEBUGGERS
and cannot be used as the network driver's clock. The native test requires
checkpoints to run with debuggers disabled. Small packets are flushed promptly;
TCP_NODELAY is applied to client sockets after connection, and accepted sockets.
Protocol 3 is required on every participant because cable packets now carry
clock timestamps and checkpoint acknowledgements. Older builds are incompatible.

Native separate-process diagnostics pass all four multiplayer slot patterns
and two-player normal 8/32-bit transfers. The actual Host/Leave UI preserves a
loaded game's core, RAM and save metadata. See the package's TESTING.txt and
diagnostic reports for commercial game coverage and limits.
FireRed/LeafGreen both reach the Cable Club trade room over separate processes;
a complete saved cable trade remains unvalidated.

Hardware timing, radio races,
connection recovery, undocumented commands, nonzero disconnect notification
payloads, firmware multiboot, savestate synchronization, real WAN latency, battles,
Mystery Gift and other games remain open work. The Qt frontend retains its
four-window limit; the medium itself permits one parent and four children.

### Online wait-send flow control

A receiver on another PC may take longer to consume a mailbox than a local
sender takes to submit its next command. The online host defers a wait-type
0x25/0x37 send while the previous mailbox is occupied. It stores one validated
request per authenticated peer and releases it when the mailbox becomes free.
A 250 ms grace deadline bounds the wait; non-wait 0x24 sends retain their existing
behavior. Reset cancels a deferred request. This is an online transport policy;
the shared local RFU protocol implementation is unchanged.

### Qt audio recovery during online sessions

Online latency can empty the audio source. The Qt 6 Windows backend stops pulling
when idle and listens for QIODevice::readyRead. Re-entering QAudioSink::start from
its stateChanged callback can leave it idle while the emulation thread waits on
its full audio buffer. Online sessions defer a readyRead notification until
samples are available, retaining the existing sink and checking recovery before
stopping the retry timer. The ordinary offline audio path is preserved. Since the
2026-10-25 test build, online audio also keeps the output clock active with
silence during network gaps. Padding is limited to one 20 ms block, even when
QIODevice requests a larger internal read-ahead buffer.
The private game harness can enable normalSpeed, audioSync, mute and volume to
exercise the actual audio pacing path and capture serial/audio snapshots.

Reference: https://github.com/qt/qtmultimedia/blob/v6.7.3/src/multimedia/windows/qwindowsaudiosink.cpp

## Protocol references

Behavior was researched using these primary implementation/research sources.
The new module is original code; gpSP source was used as a behavioral reference,
not imported into this tree.

- [Hardware captures and command documentation](https://github.com/afska/gba-link-connection/blob/master/docs/wireless_adapter.md)
- [gpSP RFU implementation](https://github.com/davidgfnet/gpsp/blob/master/rfu.c)
- [Pokémon Emerald RFU library](https://github.com/pret/pokeemerald/blob/master/src/librfu_rfu.c)
- [Emerald serial interrupt handshake](https://github.com/pret/pokeemerald/blob/master/src/librfu_intr.c)
- [Nintendo SDK identification startup](https://github.com/pret/pokeemerald/blob/master/src/librfu_sio32id.c)
- [FireRed/LeafGreen adapter reset](https://github.com/pret/pokefirered/blob/master/src/librfu_stwi.c)
- [mGBA FAQ: upstream Wireless Adapter status](https://mgba.io/faq.html)

The SDK's child-list parser reads the slot byte at bits 16–23. This was checked
against the implementation when research prose disagreed about its location.
