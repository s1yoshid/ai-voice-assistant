# AI Voice Assistant

Author: Shuusei Yoshida

A push-to-talk voice assistant built on the M5Stack Atom Echo (ESP32-PICO). Hold the button and speak. The device streams microphone audio over a WebSocket to a FastAPI server running in Docker. The server transcribes the speech, sends the text to a local LLM, turns the reply into speech, and streams that audio back to the device's speaker.

**Current status:** the full pipeline works end to end (mic -> speech-to-text -> LLM -> text-to-speech -> speaker), including a long reply. The first second or so of playback can still sound garbled, and the server waits for the whole reply before it speaks. See [Known limitations](#known-limitations).

## How it works

```
Atom Echo (multitask-testing build)                       Server (Docker, Python / FastAPI)
  recordTask   SPM1423 mic -> 3 record buffers
                    -> record ring buffer
  networkTask  ring buffer -> sendBIN        --------->   /ws  (port 8080)
               text + audio frames           <---------     1. collect mic audio until STOP_STREAM
  loop()       button, mic/speaker switch                   2. speech-to-text   (audio.cpp, Qwen3-ASR)
               playback ring buffer -> speaker              3. LLM reply        (llama.cpp, Responses API)
                                                            4. text-to-speech   (audio.cpp, 24 kHz)
                                                            5. stream 2,048-byte chunks, then PLAYBACK_DONE

Linux box on the LAN, CPU only:  llama.cpp (:8080)   audio.cpp server (:8082, ASR + TTS)
```

**Push to talk.** Hold the button to record and release to stop. Pressing the button also stops any playback in progress. The device then sends the text message `STOP_STREAM` to end the utterance.

**WebSocket protocol on `/ws`:**

| Direction | Message |
|---|---|
| Device -> server | Binary frames of 16 kHz, 16-bit mono PCM (3,200 bytes each) |
| Device -> server | Text `STOP_STREAM` when the recording is finished |
| Server -> device | Text status messages (`Processed (N bytes ...)`, `final_audio_playload length: N`), which the device only prints to serial |
| Server -> device | Binary frames of 24 kHz, 16-bit mono PCM (2,048 bytes each), paced in real time |
| Server -> device | Text `PLAYBACK_DONE` after the last audio chunk |

## Services on the Linux box

The server in this repo is only the orchestrator. The heavy models run on a separate machine on the same network. Mine is an older CPU-only Linux box, so everything is configured to run without a GPU.

| Service | Port (mine) | Used for |
|---|---|---|
| llama.cpp server | 8080 | LLM replies (OpenAI Responses API) |
| [audio.cpp](https://github.com/0xShug0/audio.cpp) `audiocpp_server` | 8082 | Speech-to-text (`/v1/audio/transcriptions`, model `qwen3-asr`) and text-to-speech (`/v1/audio/speech`) |

The server talks to both through the OpenAI Python library. audio.cpp does not document OpenAI compatibility, but the two calls used here work with the library as it is. Speech responses come back as WAV, and the server strips the header and forwards the raw 24 kHz samples. The `response_format="pcm"` option of the OpenAI library was ignored by audio.cpp in my tests, so the code checks for a `RIFF` header and does not rely on the option.

audio.cpp is built with `scripts/build_linux.sh --deployment-build --backend cpu --target audiocpp_server`. Model files are downloaded separately from the Hugging Face repo `audio-cpp/audio.cpp-gguf` and listed in the server's `server.json` (host `0.0.0.0`, backend `cpu`, `lazy_load` on). The TTS model is `pocket_tts_small` with the voice `alba`; the voice needs its `embeddings/alba.safetensors` file next to the model. Use absolute model paths in `server.json`. See the audio.cpp documentation for the full config format.

The speech-to-text model is Qwen3-ASR (English and Japanese), which replaced a `ggml-base` whisper.cpp setup.

## FreeRTOS task design

### Why the split

In the single-loop design, `sendBIN` runs in the same loop that feeds the microphone. I saw individual sends take up to about 983 ms, which left the mic queue empty and dropped audio in the middle of an utterance. `WiFi.setSleep(false)` brought the slowest send I measured down to about 55 ms, but recording still should not depend on how long the network takes.

### Tasks (`multitask-testing`)

| Task | Priority | Stack | Core | Responsibility |
|---|---|---|---|---|
| `loop()` (Arduino loop task) | 1 (Arduino default) | Arduino default | default | Button handling, switching between mic and speaker, playback from the playback ring buffer |
| `networkTask` | 2 | 5 KB | 1 | Connects Wi-Fi and the WebSocket, makes all WebSocket calls, drains the record ring buffer, queues inbound audio into the playback ring buffer |
| `recordTask` | 3 | 4 KB | 1 | Feeds `M5.Mic.record()` and pushes filled buffers into the record ring buffer |

`networkTask` prints its stack high-water mark after each `STOP_STREAM`. Check it before lowering a stack size again.

### Handoff between tasks

- **Record ring buffer:** a 32,768-byte FreeRTOS no-split ring buffer. Each item is one 3,200-byte record buffer (100 ms of audio), so it holds about 10 items, or roughly 1 second.
- **Non-blocking producer:** `recordTask` sends with a timeout of 0. If the ring buffer is full, the chunk is dropped and a message is logged, so recording never waits on the network.
- **Record buffers:** three buffers of 1,600 samples rotate through `M5.Mic.record()`. A buffer is copied into the ring buffer two `record()` calls after it was queued.
- **End of recording:** on button release, `loop()` tells `recordTask` to flush the remaining buffers and waits for it. It then sets `recording_stop_requested`, and `networkTask` sends `STOP_STREAM` once the ring buffer is empty.
- **Playback ring buffer:** `networkTask` copies each inbound 2,048-byte chunk into a no-split ring buffer with 4 slots. `loop()` takes one chunk at a time, calls `M5.Speaker.playRaw()` at 24,000 Hz, and returns the item once that chunk has finished playing.
- **Mic and speaker are exclusive.** `enableMic()` shuts the speaker down and `enableSpeaker()` shuts the mic down. The speaker is on by default.

### Debug output in the current build

- `[MIC] queue empty: samples lost` is logged if the mic queue runs dry. One warning at call 1, at the start of a recording, is expected.
- `[WS] slow send` is logged for any send over 50 ms.
- For each received audio chunk, the device logs the time since the previous chunk, its length, and the free space in the playback ring buffer. A WiFi status line with RSSI and free heap is printed about once a second while idle.
- These debug statements are noisy and will be removed or put behind a flag.

### Audio parameters

| Item | Value |
|---|---|
| Capture format | 16,000 Hz, mono, 16-bit signed PCM (`int16_t`) |
| Capture buffering | 3 buffers of 1,600 samples (3,200 bytes), one WebSocket send per buffer |
| Capture ring buffer | FreeRTOS no-split, 32,768 bytes |
| Playback format | 24,000 Hz, mono, 16-bit signed PCM (the TTS output rate, so no resampling) |
| Playback chunk | 2,048 bytes = 1,024 samples = about 42.7 ms of audio |
| Playback ring buffer | FreeRTOS no-split, 4 slots of 2,048 bytes |
| Server send pacing | `asyncio.sleep(0.0426)` between chunks, which is about real time at 24 kHz |

If the TTS model changes, update the playback rate in `multitask_test.cpp` and the sleep in `server/app/main.py` together. The sleep must equal the chunk duration, which is `chunk_bytes / 2 / sample_rate`. Sending slower than real time causes underruns, and removing the sleep overflows the playback ring buffer and drops chunks.

## Repository layout

```
firmware/        ESP32 firmware (PlatformIO project)
  src/main.cpp            original single-loop build (older, 16 kHz playback)
  src/multitask_test.cpp  FreeRTOS task split with playback (current build)
server/          FastAPI WebSocket server and Dockerfile
*.code-workspace VS Code workspace file
```

Two PlatformIO environments exist:

| Environment | Source file | State |
|---|---|---|
| `multitask-testing` | `src/multitask_test.cpp` | Current. Record task, network task and playback, matching the 24 kHz server pipeline. |
| `m5stack-atom-echo` | `src/main.cpp` | Original single-loop design, kept for reference. It expects 16 kHz audio from the server, so it does not match the current server. |

## Hardware

- M5Stack Atom Echo (ESP32-PICO-D4, SPM1423 PDM microphone, built-in speaker)
- USB cable for flashing
- A computer on the same Wi-Fi network to run the server (Docker)
- A machine on the same network for the models (llama.cpp and audio.cpp; mine is CPU-only)

## Running it

### 1. Server (requires Docker)

```bash
cd server
cp .env.example .env    # then fill in the values below
docker build -t server:latest .
docker run -d -p 8080:8080 --env-file .env --name my-running-server server:latest
```

All six settings are required, and the server will not start without them:

| Setting | Meaning |
|---|---|
| `LLM_BASE_URL` | llama.cpp server, e.g. `http://192.168.x.x:8080` |
| `LLM_MODEL` | Model name sent with each LLM request |
| `STT_BASE_URL` | Required by the settings class, but currently not read: speech-to-text requests go to `TTS_BASE_URL` because audio.cpp serves both |
| `TTS_BASE_URL` | audio.cpp server, e.g. `http://192.168.x.x:8082` |
| `TTS_MODEL` | Model name configured in audio.cpp's `server.json` |
| `TTS_VOICE` | Voice name for that model |

The device connects to `ws://<server-ip>:8080/ws`. Use the LAN IP of the machine running Docker, and allow port 8080 through that machine's firewall. The models machine must also allow the LLM and audio.cpp ports from the Docker host, and you can check this from inside the container with `curl http://<models-ip>:8082/health`.

Other endpoints for testing: `GET /testllm` (LLM round trip), `/ws/echo` (text echo) and `/ws/record` (saves an utterance as `voice_audio.wav`).

### 2. Firmware (VS Code + PlatformIO)

1. Open the workspace file in VS Code with the PlatformIO extension installed.
2. Copy `firmware/secrets.h.example` to `firmware/src/secrets.h` and fill in your values. The port is a number, without quotes:
   ```c
   #define SECRET_SSID "your-wifi-name"
   #define SECRET_PASS "your-wifi-password"
   #define SECRET_HOST "192.168.x.x"
   #define SECRET_PORT 8080
   #define SECRET_URL  "/ws"
   ```
3. Upload to the Atom Echo, from PlatformIO or the command line:
   ```bash
   cd firmware
   pio run -e multitask-testing -t upload
   pio device monitor
   ```

### Library pinning (important)

`platformio.ini` pins `M5Unified@0.2.15` and `M5GFX@0.2.27`. With M5Unified alone, PlatformIO pulls in M5GFX 0.3.0, which detected the Atom Echo as an Atom Lite on my unit and left the microphone unable to record. Pinning M5GFX below 0.3.0 fixes it. Check this before updating dependencies.

## Troubleshooting notes

- **Wi-Fi/WebSocket stalls with Docker Desktop on Windows.** For a while, playback stalled for 2 to 4 seconds per chunk and the device disconnected on the links2004 library's 5 second read timeout. Ping times to the device spiked whenever the server sent data. A small Go server with the same protocol ran cleanly on the laptop outside Docker and on the Linux box, but stalled inside Docker on the laptop. The stalls went away after I updated Docker Desktop and switched from the WSL 2 backend to Docker VMM. I have not proven which of the two changes fixed it. If you see the same pattern, test the server outside Docker first.
- **No sound or garbled audio.** Check that the server's chunk size and sleep, and the firmware's playback rate, all match the TTS sample rate (see Audio parameters).

## Known limitations

- **Garbled start of playback.** In a test with a long reply, the first second or so was garbled before playback settled. I have not found the cause yet. Possible causes are the 4-slot playback ring overflowing when the first chunks arrive faster than they play, speaker start-up, or the audio itself.
- **Playback waits on the whole reply.** The server finishes the LLM reply and the whole TTS synthesis before it sends any audio, so the delay before speech grows with the length of the reply.
- **Playback runs in `loop()`.** It plays one chunk at a time and waits for it to finish before taking the next, so a gap between chunks is possible. The server sends at a fixed `sleep` interval and does not use a clock-based schedule.
- **Server error handling.** If speech-to-text, the LLM or TTS fails, the failure is logged, but the code then uses a variable that was never set. The exception ends the WebSocket handler, the connection closes, and the device reconnects after 5 seconds.
- **English-only voice.** The TTS model I use, `pocket_tts_small`, is English only. Speech-to-text and the LLM already handle Japanese, but the spoken reply does not.
- **Debug output.** The firmware still prints a lot of serial debug output, which is meant to be removed.
- **Untested hardware.** Tested on one Atom Echo, one Windows development machine and one CPU-only Linux box.

## Roadmap

- Stream the LLM output, split it into sentences, run TTS per sentence and start playback while the model is still generating.
- Move TTS to a multilingual model (audio.cpp provides Kokoro-82M) and choose the voice per request from the language of the reply.
- Configure audio.cpp with both models (ASR and TTS) loaded lazily and unloaded after 5 minutes idle, so one service replaces separate ASR and TTS servers.
- Fix the garbled start and make playback more robust: queue two chunks ahead in the speaker, use a larger playback ring buffer, count underruns and dropped chunks, and pace server sends by clock.
- Add per-stage latency logging on the server (speech-to-text, LLM, TTS, first audio chunk sent) and measure end-to-end latency.
- Handle failures in each pipeline stage and tell the user when something went wrong.
- Remove the debug statements from the firmware.

## Tech

C++ (Arduino framework on PlatformIO), FreeRTOS, M5Unified / M5GFX, links2004/WebSockets, FastLED (original build only), Python, FastAPI, WebSockets, OpenAI Python library, Docker, llama.cpp, audio.cpp.
