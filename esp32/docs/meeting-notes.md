# Meeting recording (Phase 1)

Record a meeting on the gadget itself, then upload it to a receiver you run,
which assembles the audio and drafts a summary （決策 / 待辦含負責人期限 /
未決問題 / 需開 Jira 或影響 SyRS-SRS 的項目）. This is the self-built
equivalent of a notes feature for boards whose flash has room: checked on
the Waveshare ESP32-S3-Touch-AMOLED-1.75C (32 MB flash, 8 MB PSRAM).

Phase 1 scope: one recording at a time, stored on the device as Opus
segments, uploaded when you stop. No live transcription, no speaker
separation, no pause. Upload-while-recording and resume are Phase 2.

## How it works

- The mic (16 kHz mono, the usual `muse_audio` path) is encoded with the
  SDK's existing Opus encoder (`mg_opus`: CELT-only, 20 ms frames,
  16 kb/s CBR, 40-byte packets) — the same format the BLE gadget audio
  uses, built here without BLE audio.
- Audio lands on a dedicated 15 MB `notes` LittleFS partition in the
  second half of the 32 MB flash, which `partitions_muse.csv` leaves
  unused: about 125 minutes. One segment file per minute
  (`<session>_<index>.mnote`, 64-byte header + raw Opus packets), so a
  power cut loses at most the open minute.
- On stop, each segment is POSTed to a receiver URL you configure, with a
  bearer token if you set one. Segments are deleted from the device only
  after the receiver accepts every one; a failed upload keeps them, and
  `notes.upload` retries.
- The receiver is `tools/meeting-notes/` in this repo: it validates and
  stores segments, muxes them into `session.ogg` (Ogg Opus), optionally
  transcribes (faster-whisper or your own command), and writes a
  fixed-format `summary.md` draft. The draft's classification is a keyword
  heuristic — decisions, owners, and deadlines need confirmation against
  the transcript before anyone acts on them.

## Build

Meeting notes switch the partition table, so they are an opt-in overlay,
off in every default build:

```sh
cd esp32
MUSE_CJK=1 MUSE_CALLS=1 MUSE_MEETING=1 tools/muse/board.sh build s3
```

(`MUSE_CJK`/`MUSE_CALLS` are just the example owner's other options; drop
what you don't use. `MUSE_MEETING=1` adds
`devices/sdkconfig.muse-meeting-notes`, which sets
`CONFIG_MUSE_MEETING_NOTES=y` and selects `partitions_muse_notes.csv`.)

## First flash: read this

The notes table adds a partition at 0x1000000. **OTA never rewrites the
partition table**, so the first flash with this build must be over USB:

1. Back up the current flash first (`tools/flash_backup.py`), so you can
   go back exactly as you were.
2. Flash over USB as usual (`tools/muse/board.sh flash s3 PORT` with the
   same environment options). Pairing and Wi-Fi survive: NVS does not move.
3. The notes partition is formatted on first use only if it is verifiably
   blank; a partition that fails to mount is never auto-formatted.
4. Later OTA updates keep this table. An OTA to a build without meeting
   notes keeps the partition and any segments on it, untouched and
   unread; flashing back over USB with the old table orphans them the
   same way. Neither erases recordings by itself — but a full
   `erase-flash` does, as it does everything.
5. Don't accept an official OTA if you want to keep this feature: it
   replaces the firmware (the table and segments stay, the recorder
   goes). Rebuild and reflash your own image instead.

Only 32 MB boards may use this table. The shared `partitions_muse.csv`
is unchanged, so 16 MB boards build and flash exactly as before.

## Set up the receiver and the device

On a computer on the same network (Phase 1 path):

```sh
export MNOTE_TOKEN='choose-a-long-random-token'
python3 tools/meeting-notes/mnote.py serve --host 0.0.0.0 --port 8765 \
    --storage ~/meeting-notes-data
```

On the device, over the wired USB console (the token is stored in NVS,
never in the repo or the image, and is never printed back):

```
>notes.endpoint=http://<computer-LAN-IP>:8765/upload
>notes.token=<the same token>
>notes.status
```

Plain HTTP sends meeting audio unencrypted: trusted LAN only, for
validation. For regular use put the receiver behind HTTPS (the device
verifies certificates with the ESP-IDF CA bundle) or a private tunnel.
Whether a custom endpoint on a Muse VM is reachable from the device is
not verified; the LAN receiver is the known-good Phase 1 path.

## Record

Any of:

- Hold the aux (bottom/PWR) button about a second — until the
  "Hold to power off" hint — and let go: toggles recording. (Holding on
  to 1.5 s still powers off; a short press still sleeps; a double press
  still toggles phone setup.)
- Settings > Sound > Meeting recording switch.
- Console: `>notes.start`, `>notes.stop`, `>notes.status`,
  `>notes.upload` (retry a kept session).

While recording, the screen shows `REC HH:MM:SS` with a level bar and the
mic ring stays lit; the screen does not sleep. Put the gadget in the
middle of the table: the dual mics mix down with no beamforming, so
voices past about two metres get muddy. While recording, the recorder
owns the mic: the voice loop hears silence, so the wake word and voice
notes pause until recording stops, and talk-button presses are swallowed
with a hint. (Two codec readers split the samples and starve each other;
the first hardware test recorded almost nothing that way.)

Stopping uploads immediately if an endpoint is set; the caption reports
the result. With no endpoint, or if the upload fails, segments stay on
the device (`notes.status` shows space used) until a later
`notes.upload` succeeds. Recording stops by itself when the partition
is nearly full.

## Privacy and consent

- Recording is always an explicit action, with a visible `REC` caption,
  level bar, mic ring, and start/stop chirps. There is no hidden mode.
  Still, tell the room: in Taiwan, recording a meeting you take part in
  with participants' knowledge is the safe course.
- Segments on the device are unencrypted; anyone with the gadget and a
  cable can read them. They are deleted after a successful upload, which
  keeps the exposure window short — upload promptly.
- Check your employer's policy before recording work meetings or sending
  audio to a receiver: customer details and unreleased specs may be
  covered by it. The endpoint and token are yours to point at storage you
  control.
- The upload token and the SDK token are separate; either can be rotated
  without the other (`notes.token=...` again, or revoke the SDK token at
  gadgets.muse.ai).

## Known limitations (Phase 1)

- Not yet verified on hardware by the author of this change: build and
  host tests pass, but mic level, battery drain while recording, Wi-Fi
  upload on a real network, and the aux-button gesture need a device
  check. Expect to tune mic gain (Settings > Sound) for your room.
- No pause/resume, no face-down pause, no per-session management on the
  device; one pending session is retried per `notes.upload` call.
- No diarization: the transcript does not say who spoke, so owners in
  the summary draft are inferred from context and must be confirmed.
- Enterprise Wi-Fi (802.1X, captive portals) may keep the gadget off the
  network in the meeting room; recording still works offline and uploads
  later from a network it can join.
- Long meetings on battery: keep it plugged in. Power draw while
  recording is unmeasured.
