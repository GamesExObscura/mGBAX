# Qt audio backport, 2026-10-31

Source: https://github.com/mgba-emu/mgba/tree/52de910807c0178d6cfb088aa350952569e8f08f/src/platform/qt

The four AudioDevice/AudioProcessorQt .cpp/.h files are based on that upstream
commit, under their original MPL-2.0 notices. Source hashes are in
`diagnostics/qt-audio-upstream-2026-10-31.json` at the package root.

Adaptations to this older fork:
- Omit explicit moc includes; this tree uses its existing CMake AUTOMOC setup.
- Express mAudioBufferFull as Available == Capacity using the older buffer API.
- Retain existing active-room-only 20 ms maximum silence padding and minimum
  availability. A disconnected session returns only its real available count.
- Retain sink-state/error properties for private diagnostic snapshots. They do
  not restart, recover or otherwise control the sink.

Removed: custom const-refill/read-ahead accounting, sink restart/recheck code,
and the separate Qt recovery timer from the preceding audio builds. The update
and readyRead timer now follows upstream sample delivery.

No CPU, GB/GBA audio core, shared resampler, RFU or cable source changes are
part of this backport. Fresh-open replay is a private test option only.
