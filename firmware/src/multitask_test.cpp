#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <M5Unified.h>
#include "freertos/ringbuf.h"

#include "secrets.h"

const char *WIFI_SSID = SECRET_SSID;
const char *WIFI_PASSWORD = SECRET_PASS;
const char *WS_SERVER_HOST = SECRET_HOST;
uint16_t WS_SERVER_PORT = SECRET_PORT;
const char *WS_SERVER_URL = SECRET_URL;

WebSocketsClient ws_client;
RingbufHandle_t buf_handle; // global so task can't see a null handle
RingbufHandle_t buf_handle2; // global so task can't see a null handle

// ─── Audio constants ───────────────────────────────────────────────────────────
#define SAMPLE_RATE          16000
#define AUDIO_CHUNK_SIZE     2048                               // Bytes per inbound playback chunk

// ─── Recording ──────────────────────────────────────────────────
#define NUM_REC_BUFFS 3
#define REC_BUFF_SIZE 1600                                // Size of record buffer in audio samples

static int16_t recordBuffer[NUM_REC_BUFFS][REC_BUFF_SIZE];
int activeBuffer = 0;
int calls = 0;
// global for coordinating recording between tasks
volatile bool recording, recording_buffer_flushed, recording_stop_requested = false;

uint32_t t0 = 0;

void enableMic()
{
    M5.Speaker.end();

    auto mic_cfg = M5.Mic.config();
    M5.Mic.config(mic_cfg);
    M5.Mic.begin();
}

void enableSpeaker()
{
    M5.Mic.end();

    auto spk_cfg = M5.Speaker.config();
    M5.Speaker.config(spk_cfg);
    M5.Speaker.begin();
}

void ws_event_callback(WStype_t type, uint8_t * payload, size_t length)
{
    switch(type) {
		case WStype_DISCONNECTED:
			Serial.printf("[WSc] Disconnected! time: %u ms\n", millis());
			break;
		case WStype_CONNECTED:
			Serial.printf("[WSc] Connected to url: %s\n", payload);
            Serial.printf("[WSc] stack free: %u bytes\n", uxTaskGetStackHighWaterMark(NULL));
			break;
		case WStype_TEXT:
			Serial.printf("[WSc] get text: %s\n", payload);
			break;
		case WStype_BIN:
			{
				uint32_t t1 = millis() - t0;
				Serial.printf("[WSc] received time after last chunk: %u ms\n", t1);
				Serial.printf("[WSc] get binary length: %u\n", length);
				// Send an item to ring buffer
				UBaseType_t res =  xRingbufferSend(buf_handle2, payload, length, pdMS_TO_TICKS(10));
				if (res != pdTRUE) {
					printf("Failed to send item to ring buffer\n");
				}
				Serial.printf("[WSc] playback ring buffer free size: %u bytes\n", xRingbufferGetCurFreeSize(buf_handle2));
				t0 = millis();
				break;
			}
		case WStype_ERROR:
            Serial.println("[WSc] error occured.");
			break;
		case WStype_FRAGMENT_TEXT_START:
		case WStype_FRAGMENT_BIN_START:
		case WStype_FRAGMENT:
		case WStype_FRAGMENT_FIN:
			break;
	}
}

void networkTask(void *parameter) {
	// test purposes
	WiFi.mode(WIFI_STA);       // make sure the radio is in station mode first
    WiFi.disconnect(true);
    delay(100);

    int numSsid = WiFi.scanNetworks();
    Serial.printf("Scan result: %d\n", numSsid);   // -2 = scan failed, 0 = nothing found

    for (int i = 0; i < numSsid; i++) {
        Serial.printf("%d) %s  ch %d  %d dBm\n", i, WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i));
    }

    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED)
    {
        delay(500);
        Serial.print(".");
    }
    WiFi.setSleep(false); // so connection doesn't sleep leading to long sends after long idle session

    Serial.printf("\nConnected: %s\n", WiFi.localIP().toString().c_str());

    ws_client.onEvent(ws_event_callback);

    Serial.println("Connecting to WebSocket server...");

    ws_client.begin(WS_SERVER_HOST, WS_SERVER_PORT, WS_SERVER_URL);

    // try every 5000 ms again if connection has failed
    // idk if this happens every time connection disconnects or just initially
    ws_client.setReconnectInterval(5000);

    while(true) {
        ws_client.loop();

		// only do stuff when client is connected
		if(ws_client.isConnected()) {
			//Receive an item from no-split ring buffer
			size_t item_size;
			char *item = (char *)xRingbufferReceive(buf_handle, &item_size, pdMS_TO_TICKS(10));
	
			//Check received item
			if (item != NULL) {
				// send item from ring buffer to server over websocket
				uint32_t t0 = millis();
				// static uint32_t sent = 0; // artificial 800 ms stall for websocket used during testing
				//if (++sent == 50) vTaskDelay(pdMS_TO_TICKS(800));
				bool status = ws_client.sendBIN((uint8_t *)item, item_size);
				uint32_t dt = millis() - t0;
                if (dt > 50) Serial.printf("[WS] slow send: %u ms\n", dt);
				if(!status) {
					Serial.println("sendBIN failed.");
				}
	
				//Return Item
				vRingbufferReturnItem(buf_handle, (void *)item);
			} else if (recording_stop_requested) { // send text to backend to initiate next steps
				ws_client.sendTXT("STOP_STREAM");
				recording_stop_requested = false;
				Serial.printf("[WSs] stack free: %u bytes\n", uxTaskGetStackHighWaterMark(NULL));
			}
		} else {
			vTaskDelay(pdMS_TO_TICKS(1)); // add delay in case ws not connected so we don't start core
		}

		vTaskDelay(pdMS_TO_TICKS(1)); // add delay so cpu can switch off task
    }
}

void recordTask(void *parameter) {
	while(true) {
		if(recording) { // mid recording session
			if (calls >= 1 && M5.Mic.isRecording() == 0) {
				Serial.println("[MIC] queue empty: samples lost");
				Serial.printf("[MIC] millisecond time: %d\n", millis());
				Serial.printf("[MIC] call number: %d \n", calls);
			}
			if (M5.Mic.record(&recordBuffer[activeBuffer][0], REC_BUFF_SIZE)) {
				activeBuffer = (activeBuffer + 1) % 3;

				if (++calls >= 3) {
					// Send an item to ring buffer
					UBaseType_t res =  xRingbufferSend(buf_handle, recordBuffer[activeBuffer], sizeof(recordBuffer[activeBuffer]), pdMS_TO_TICKS(0));
					if (res != pdTRUE) {
						printf("Failed to send item to ring buffer\n");
					}
				}
			}
		} else if (!recording && calls > 0) { // recording ended with pending record calls
			while (M5.Mic.isRecording()) vTaskDelay(1); // let queued requests finish

			// on button release, its possible to have 0,1,2 staging buffers worth of data still not in the ring buffer
			int unsent = (calls < 2) ? calls : 2;
			// loop over each staging buffer and put it in the ring buffer
			// make sure to add the staging buffers into the ring buffer in the right order
			for (int i = 0; i < unsent; i++) {
				int idx = (activeBuffer - unsent + i + 3) % 3;
				if (xRingbufferSend(buf_handle, recordBuffer[idx],
									sizeof(recordBuffer[idx]), 0) != pdTRUE) {
					printf("Failed to send item to ring buffer\n");
				}
			}

			// reset variables for next recording session
			calls = 0;
			activeBuffer = 0;
		} else if (!recording_buffer_flushed) { // run this in a separate check in the case we stop holding the button before calls > 0
			// signal networkTask that recording session is finished
			recording_buffer_flushed = true;
		}
		
		vTaskDelay(pdMS_TO_TICKS(1)); // add delay so cpu can switch off task
	}
}

void setup() {
	auto cfg = M5.config();
    M5.begin(cfg);

    Serial.begin(115200);

	Serial.println("Atom Echo initialised");

    Serial.println("Board ID: " + String(int(M5.getBoard())));

	//Create record ring buffer
    buf_handle = xRingbufferCreate(32768, RINGBUF_TYPE_NOSPLIT);
    if (buf_handle == NULL) {
        printf("Failed to create record ring buffer\n");
    }

	//Create playback ring buffer
    buf_handle2 = xRingbufferCreate((2048 + 8) * 4, RINGBUF_TYPE_NOSPLIT);
    if (buf_handle2 == NULL) {
        printf("Failed to create playback ring buffer\n");
    }

    // xTaskCreate(networkTask, "networkTask", 1024  * 6, NULL, 2, NULL);
	// xTaskCreate(recordTask, "recordTask", 1024  * 6, NULL, 3, NULL);

	xTaskCreatePinnedToCore(networkTask, "networkTask", 1024  * 5, NULL, 2, NULL, 1);
	xTaskCreatePinnedToCore(recordTask, "recordTask", 1024  * 4, NULL, 3, NULL, 1);

	enableSpeaker(); // default to speaker on startup

	Serial.println("Hold button to record.");
}

void loop() {
	// read state updates, and minimize blocking operations as much as possible
	// otherwise, button state changes may not be captured in a timely manner
	M5.update();

	// Playback
	if (M5.Speaker.isEnabled() && !M5.Speaker.isPlaying()) {
		static uint32_t lastPrint = 0;
		if (millis() - lastPrint >= 1000) {
			lastPrint = millis();
			Serial.printf("[WiFi] RSSI: %d dBm, heap: %u\n", WiFi.RSSI(), ESP.getFreeHeap());
		}

		//Receive an item from no-split ring buffer
		size_t item_size;
		char *item = (char *)xRingbufferReceive(buf_handle2, &item_size, pdMS_TO_TICKS(10));

		//Check received item
		if (item != NULL) {
			M5.Speaker.playRaw((const int16_t *)item, item_size / sizeof(int16_t),
                               SAMPLE_RATE, false, 1, 0);

            // Return item to ring buffer *after* handing pointer to DMA.
            // playRaw with stop_current_audio=false queues internally, so the
            // DMA will keep reading this memory until the chunk finishes.
            // We must NOT return the item until playback of this chunk is done.
            // So we wait here (briefly, in loop — not in callback).
            while (M5.Speaker.isPlaying())
                vTaskDelay(pdMS_TO_TICKS(1));

            vRingbufferReturnItem(buf_handle2, item);
		}
	}

	// one time setup of mic on recording start
	if (M5.BtnA.wasPressed()) {
		enableMic();
		Serial.println("[PLAY] Stopped.");
		Serial.println("[REC] Started.");
		// tell record_task to start
		recording = true;
	}

	// mid recording session (do nothing and let record_task handle this)

	// cleanup on end of recording session
	if (M5.BtnA.wasReleased()) {
		// tell record_task to cleanup
		recording = false;
		recording_buffer_flushed = false;
		while (!recording_buffer_flushed) vTaskDelay(1); // wait for recordTask to finish cleanup
		// tell network_task we are done recording (do this before or after mic teardown?)
		recording_stop_requested = true;
		Serial.println("[REC] Stopped.");

		enableSpeaker();
		Serial.println("[PLAY] Started.");
	}

	vTaskDelay(1); // add delay so cpu can switch off task
}