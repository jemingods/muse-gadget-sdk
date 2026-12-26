# Meeting-notes receiver (Phase 1)

Receives meeting-recording segments from the gadget
(`CONFIG_MUSE_MEETING_NOTES`, see `esp32/docs/meeting-notes.md`), assembles
them into an Ogg Opus file, optionally transcribes, and writes a
fixed-format summary draft (`summary.md`: 決策 / 待辦含負責人期限 /
未決問題 / 需開 Jira 或影響 SyRS-SRS 的項目 / 逐字稿).

Python 3 standard library only.

## Run it on your LAN (Phase 1 path)

```sh
export MNOTE_TOKEN='choose-a-long-random-token'
python3 mnote.py serve --host 0.0.0.0 --port 8765 --storage ~/meeting-notes-data
```

Then set the same endpoint and token on the device (USB console, wired only):

```
>notes.endpoint=http://<this-computer-LAN-IP>:8765/upload
>notes.token=<the same token>
```

The token is stored in the device's NVS, never in the repo. Without
`MNOTE_TOKEN` the receiver refuses to bind beyond localhost.

Privacy: plain HTTP on a LAN sends meeting audio unencrypted. Use it only on
a trusted network for Phase 1 validation. For anything beyond that, put the
receiver behind an HTTPS reverse proxy (the device verifies certificates
with the ESP-IDF CA bundle) or a private tunnel, and keep the token set.
Meeting audio is sensitive: tell participants you are recording.

## What lands where

```
<storage>/<session_id>/
  <session_id>_0000.mnote   raw segments as uploaded (kept for re-assembly)
  session.ogg               Ogg Opus, 16 kHz mono (ffmpeg/players decode it)
  transcript.txt            only when a transcriber ran
  summary.md                fixed-format draft, marked as needing confirmation
```

Assembly runs automatically when the final segment arrives and none are
missing. Re-uploading a segment is idempotent. A partial session can be
assembled by hand (missing segments are reported, what arrived is kept):

```sh
python3 mnote.py assemble <storage>/<session_id>
python3 mnote.py summarize transcript.txt
```

## Transcription

In order of preference:

1. `MNOTE_TRANSCRIBE_CMD`: an external command; `{input}` is replaced with
   the `.ogg` path (or the path is appended), stdout becomes the transcript.
2. `faster-whisper` if importable (model from `MNOTE_WHISPER_MODEL`,
   default `small`, language `zh`, needs `ffmpeg` to decode to WAV).
3. Neither: no transcript is invented; `summary.md` says so explicitly.

The summary's classification is a keyword heuristic draft. Decisions,
owners, and deadlines must be confirmed against the transcript (by Muse or
a human) before anyone acts on them.

## Segment format

64-byte little-endian header (`MNOTE001`, version, session id, segment
index, start time, stream parameters), then fixed 40-byte Opus packets
(16 kHz mono, 20 ms, 16 kb/s CELT — the SDK's existing `mg_opus` format).
One segment is one minute by default. See the docstring in `mnote.py`.

## Tests

```sh
python3 -m unittest discover -s tests -v
```
