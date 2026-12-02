# Optional six- or eight-channel PCM

On Linux boards with compatible ALSA drivers, each input can request a fixed channel profile:

```ini
AUDIO1=hw:0,1,0
AUDIO3=hw:0,1,2
AUDIO_OUT=hw:0,0,1
AUDIO_PROFILE1=pcm-6ch
AUDIO_PROFILE3=pcm-8ch
```

These example endpoints must be replaced with actual board device addresses. An empty profile or `pcm-stereo` retains stereo. The IEC958 transport has its own `AUDIO_RATE1/3` values.

The multichannel profiles request interleaved `S16_LE` at 48,000 Hz with exactly six or eight sample positions per frame. Each capture index is relayed to the same playback index. Speaker mapping and the negotiated sample rate require separate driver readback. The profiles accept numeric `hw:C,D` and `hw:C,D,S` devices. They reject translating devices such as `plug` and `plughw`. An unsupported profile or sample format stops the route without falling back to stereo. The relay supports channel transport and delegates source format decoding to the devices.

`alsaloop` receives `-c 6` or `-c 8` and `-a 2` so automatic slave mode cannot silently substitute a different channel count. It uses `snd_pcm_hw_params_set_rate_near`, so 48 kHz is a request. [ALSA implementation](https://github.com/alsa-project/alsa-utils/blob/v1.2.8/alsaloop/pcmjob.c)

## Validation

`check-pcm-multichannel.c` drives the production code over `snd-aloop`. It injects an independent deterministic sequence per channel, requires three exact 128-frame windows both per channel and across all interleaved samples, and checks the active kernel parameters. It also checks that a stereo-only output rejects a six- or eight-channel request, that rejected aliases do not spawn a process and that children exit and are reaped. The host test uses a bounded guest. The standalone `--self-test` detects silence, swapped, missing, duplicated and sign-inverted channels.

The original ARMv7 guest run passed 38 checks for both profiles. Valid output includes `CFMC RESULT` with `ok:true`, `CFMC DATA` with the correct channel mask and `CFMC CHANNEL` with `exact_windows=3` for every channel. These checks cover virtual kernel PCM.

## Recovery after a busy output

The viewer checks its audio child about every 200 ms. Stereo and multichannel PCM retry after an unexpected exit while the same source remains selected. Leaving the source cancels pending retries. IEC958 starts on explicit source selection.

The expanded test holds the configured output, frees it after the first failed attempt, and verifies three exact six-channel marker windows. A second run leaves the source before retry and verifies that the audio child stays stopped. ARMv7 Linux 5.4.77 and A72 Linux 6.1 passed all 50 PCM checks. Physical eARC and Sonos playback require device verification.
