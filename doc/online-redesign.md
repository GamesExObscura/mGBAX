# GB/GBC online cable and Pokemon pacing (2026-11-01)

The GB and GBC room choices have two authenticated seats and use the existing
direct IP/TCP/TLS/passphrase host. ROM hashes choose the GB-only engine without
requesting another ROM file. `OnlineGbReplica` is separate from `OnlineReplica`;
the existing GBA engine has not been edited.

Matching ROMs create two GBs from the local ROM bytes and exchange bounded raw
starting states/SRAM in memory. The original `GBSIOLockstep` coordinator and
nodes execute cooperatively. Completed video frames park unless the other GB
needs a cable wake. Inputs are buffered 4-12 frames, state/SRAM/RTC/cable state
hashes verify every 120 frames, and coordinated exit uses a verified checkpoint.
Only the local role's verified SRAM persists to its original save backing.

Different ROMs use `OnlineGbCable`: one core per PC and no foreign cartridge or
save file. `GbCableMedium` owns clock arbitration and cached outgoing SB. Each
clock first lets both CPUs catch up and report fresh SB, then clocks one byte.
Both actual completions must acknowledge before another clock starts. The
unchanged GB bit shifter clears SC and raises the serial interrupt. Fixed wire
epochs avoid accumulating ACK scheduling lateness; hardware timer wrap extends
the always-live mTimingCurrentTime rather than debugger-only global time.
Slave credit waits allow bounded ISR re-arm time, then release quiet external
ports for menus/saving. Wait ticks are 512 cycles so HALTed mid-M-cycle cores
can return to the emulation thread's wait/interrupt handler. GB-specific hooks
restore the original local node, frame callback and synchronization on detach.

Pokemon Wireless has a separate online frame clock that pumps radio ingress
while waiting for the next video deadline. Audio/video waiting is disabled only
while this adapter is attached and restored on detach. Four adapter-level air
credits acknowledge arrival independently of the single game-facing SPI mailbox;
only receive commands drain that mailbox. This retains FIFO and own-ACK barriers
without making a network response wait for another audio-paced game frame.

All shared GB/GBA C cores, local drivers, Qt audio, SDL and existing GBA online
engines are byte-identical to the previous package. Native test-only timer
guards avoid nested Windows SDL device scans during scripted frontend actions;
the normal application does not instantiate those filters.

Qualification and physical-PC/WAN limits are in `TESTING.txt`. Game-derived
test content stays private. The GB serial interrupt/pipelining was also reviewed
against [pokered's serial routines](https://github.com/pret/pokered/blob/master/home/serial.asm).

# Pokemon packet wireless (2026-10-31)

The new **Pokemon Wireless** connection is separate from the replicated engines
below. One local GBA runs the player's owned ROM/save. `PokemonRadio` wraps the
existing RFU peripheral callbacks and reuses the unchanged C SPI command parser.
The remaining four entries are cached radio descriptors, not emulated consoles.
No partner ROM, shadow machine, snapshot or input replication is involved.

The direct TLS/passphrase room relays authenticated-seat advertisements and
addressed join/accept/frame/return/drop messages. The parent radio assigns each
child slot. Radio generations reject stale data; payloads are bounded to the RFU
parent/child limits. Local status/discovery/empty reads never wait for a network
round trip. Actual pending radio exchanges wait for remote acknowledgements,
with a wall-clock timeout. There is no claim of latency-independent gameplay.

Network input is queued for the emulation thread. An unread receive mailbox is
preserved until the game reads it. The adapter acknowledges queued arrival with four air credits. Delivery into
the game-facing mailbox waits until the previous mailbox has been drained. Waiting sends
complete only after their own transmission is acknowledged. Both directions
retain FIFO payloads, including multiple child sends in one video frame. Only
unsent non-waiting transmissions may be replaced. Discovery advertisements
coalesce while the game is saving or not accessing the adapter. Identical room
membership masks coalesce, while leave/rejoin transitions are preserved. A full room allows five independent
games; the game chooses participants in an individual activity.

`PokemonGameSync` handles a stock post-battle field-return barrier that can be
missed when independent game loops reach it at different times. It is constructed
only in this new mode. Two exact USA/Europe Rev 1 ROM profiles are guarded by
header, size, CRC32 and full SHA256. A peer advertises only a bounded profile ID,
epoch, participant count and field status, never a memory address. A local,
playable, idle field with a linked peer waiting at the same epoch can re-enter
its own stock RFU standby callback in volatile IWRAM. The game sends and checks
the normal barrier packets and increments its own counter. No ready flags,
epochs, ROM files or save records are synthesized. Completion restores the
normal field sender; cancellation has a five-second wall-clock limit. Busy
menus, battle loops, unknown ROMs, different epochs and unlinked peers do not
qualify. This is a game-specific compatibility adjustment, not a general RFU
timing fix or a qualification of untested ROM revisions.

The existing OnlineReplica/Legacy implementations, shared cores, local cable/RFU
parser and audio code are unchanged. A new MultiplayerController injection branch
is selected only during this connection. Foreign games are rejected before
changing peripherals; unloading a game closes the connection. This mode uses
normal local save writes, without replicated checkpoint rollback.

Validation uses independent native Windows processes and real TCP/TLS on one
physical PC with delayed guest proxies. A five-radio packet test exercises all
four child channels together. Gameplay tests use owned FireRed/LeafGreen private
copies; those files and game-derived screenshots/states are not distributed.
Physical multi-PC/WAN qualification remains necessary. See TESTING.txt.

# Existing replicated and legacy designs (retained)

# Replicated GBA online rooms

Protocol 5, runtime ABI 4. Replicated inputs is the default. Cable rooms select
2-4 players; RFU rooms select 2-5. The room UI only uses this current engine. The legacy protocol 3 backend is
retained for internal regression tests and is not selectable from the room UI.

## Execution and ownership

Each endpoint simulates every logical GBA in the group. Its original core stays
visible; memory-backed cores represent the other players. Every core has its own
CPU, RAM, save, RTC and serial peripheral. The ROM cache reuses local effective
ROM data by SHA256, without sharing writable game state. Multiple other-title
paths can be selected; three FireRed and two LeafGreen seats reuse two ROM files
and retain five separate saves. ROMs are not transferred.

The ordinary local cable coordinator and local RFU medium run cooperatively on
one emulation thread per endpoint. No network operation occurs inside a serial
transfer. Only the original core publishes video/audio; shadow audio is cleared.
The participating original core has temporary per-instance hooks. Solo sessions
do not install them. Original hooks, sync, RTC, idle policy and local attachment
are restored on exit. Shared cores, local cable/RFU C and Qt audio are unchanged.

## Startup and lifecycle

- The host selects a fixed participant count. Preparation waits for all seats
  and games, then six probes per other endpoint choose a shared 4-12-frame buffer.
- The TLS relay broadcasts each authenticated seat's packets to all other seats.
  Peers have separate metadata, snapshot assembly, input sequence, hashes and
  exit acknowledgements. A membership generation rejects stale lobby packets.
- Raw starting-state/save bundles are capped at 2 MiB per player and integrity
  checked with SHA256. Chunks contain at most 3,072 raw bytes. Transfer bursts
  scale down with group size to bound fan-out buffering. Preparation has its own
  30-second deadline, independent of how long the host waited alone.
- ROM SHA256, BIOS, runtime ABI and machine profiles are checked. Each logical
  role uses its owner's deterministic RTC epoch. Raw loading seeds serial input
  pins and restores captured PSG phase after sound-register reconstruction.
- All machines must finish a frame before the group publishes that frame.
  Inputs are buffered, not predicted; a slower endpoint can stall the group.
- Every 120 frames, all endpoints compare full machine/save/RTC state, plus
  cable driver or RFU SPI/timing/radio state. No audio/RAM exclusion masks hide
  mismatches. Any divergence ends the session.
- Local save data is masked in memory. Only a verified local save writes to
  its backing file. Shadow cores have no persistent save paths.
- Any player can request leave. Seat zero selects a future verification boundary;
  all participants verify/acknowledge it and return to their local devices.
  An abrupt loss restores the last verified local checkpoint. Group changes
  while running end the session; active hot-joining is not implemented.

Online identity is reserved before removing the original core from the local
player list, preventing player/save-ID lookup dialogs during preparation/exit.
SDLInputDriver remains independent of logical network seat: a guest's first
physical controller is still local controller zero. BUILD_SDL_INPUT enables
controller input and the Controllers editor without changing Qt audio routing.

## Transport boundaries

TLS 1.2+, ephemeral in-memory Windows CNG identity, PBKDF2-HMAC-SHA256 with 200,000
iterations, fresh challenges and separate certificate-bound host/client proofs.
Protocol 5 has its own proof domain. No public service or NAT traversal.

Frames are limited to 8 KiB, receive buffering to 64 KiB, queued output to 256 KiB
and traffic to 600 packets/second per authenticated socket. Origins, room size,
membership generation, input order/distance, key masks, session IDs and snapshot
bounds are validated. Input waits and authentication have bounded deadlines.

## Qualification and references

See package TESTING.txt and diagnostics/online-multiplayer-2026-10-31.json for
exact builds/results. Separate native Windows processes use real TCP/TLS with
injected delay on ONE physical PC. This does not establish physical-PC/WAN or
all-game qualification. GB/GBC online uses the separate serial/state engines
described above; the retained GBA engine does not perform GB serial emulation.

- [Rebit manual](https://rebit.cc/docs/gba-link-cable): compatible Pokemon titles,
  lockstep/rollback options and coordinated save export.
- [Rebit four-player article](https://rebit.cc/blog/gba-4-player-link-cable-rooms).
- [Rebit credits](https://rebit.cc/credits): custom mGBA Dual is credited, but
  the linked mGBA site does not supply that fork's specific source.
- [Independent mGBA rollback research](https://github.com/tangobattle/mgba-rollback):
  public multi-core design; not established as Rebit's implementation.
- [mGBA Wi-Fi design](https://github.com/Aelvryx/mgba-wifi-link/blob/master/docs/gba-wifi-link.md),
  reviewed at commit 9e919b0cfbb93af7d1171570dfc6745d00eeebab. This reference is
  limited to two-player same-ROM LAN Multi-Pak, without RFU or this Qt frontend.

No reference-fork engine files were copied. Rebit's undocumented internals or
GBA Wireless Adapter support are not inferred from its cable documentation.
