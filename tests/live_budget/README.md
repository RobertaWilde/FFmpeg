# Live bitrate budget checks

`ffmpeg` can already encode variable bitrate streams, but MPEG-1/2/4 CBR
encodes insert filler bytes whenever the configured minimum rate is not
reached. The filler keeps the nominal bitrate constant, including during
static scenes, and MPEG-TS can add a second layer of null packets when
`muxrate` is set.

Two options remove that unused capacity without changing the coded pictures:

* `-cbr_padding 0` (MPEG-1/2/4 encoders) is the default: it keeps the CBR
  rate-control state and picture payload, but does not write the filler bits.
  Use `-cbr_padding 1` to restore strict padding.
* `-mpegts_flags +omit_null_packets` keeps PCR pacing, but does not write
  the MPEG-TS null packets used only to pad up to `muxrate`.

Typical live command:

```bash
ffmpeg -re -i source.mp4 \
  -c:v mpeg2video -b:v 2M -minrate 2M -maxrate 2M -bufsize 4M \
  -cbr_padding 0 \
  -muxrate 2M -mpegts_flags +omit_null_packets \
  -f mpegts udp://host:port
```

Run the acceptance check:

```bash
FFMPEG=./ffmpeg FFPROBE=./ffprobe python3 tests/live_budget_check.py
```

The script verifies static and moving scenes, quality against the baseline
CBR encode, MPEG-TS padding removal, and a two-hour run (pass
`--long-seconds 120` for a shorter smoke test).
