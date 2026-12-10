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

// ─── Audio constants ───────────────────────────────────────────────────────────
#define SAMPLE_RATE          16000
#define AUDIO_CHUNK_SIZE     2048                               // Bytes per inbound playback chunk

// ─── Recording ──────────────────────────────────────────────────
#define NUM_REC_BUFFS 3
#define REC_BUFF_SIZE 1600                                // Size of record buffer in audio samples

static int16_t recordBuffer[NUM_REC_BUFFS][REC_BUFF_SIZE];
int activeBuffer = 0;
int calls = 0;
// global for signalling network_task to send recording stream stop message
volatile bool stop_requested = false;

void enableMic()
{
    M5.Speaker.end();

    auto mic_cfg = M5.Mic.config();
    mic_cfg.sample_rate = SAMPLE_RATE;
    mic_cfg.stereo      = false;
    M5.Mic.config(mic_cfg);
    M5.Mic.begin();
}

void hexdump(const void *mem, uint32_t len, uint8_t cols = 16) {
	const uint8_t* src = (const uint8_t*) mem;
	Serial.printf("\n[HEXDUMP] Address: 0x%08X len: 0x%X (%d)", (ptrdiff_t)src, len, len);
	for(uint32_t i = 0; i < len; i++) {
		if(i % cols == 0) {
			Serial.printf("\n[0x%08X] 0x%08X: ", (ptrdiff_t)src, i);
		}
		Serial.printf("%02X ", *src);
		src++;
	}
	Serial.printf("\n");
}

void ws_event_callback(WStype_t type, uint8_t * payload, size_t length)
{
    switch(type) {
		case WStype_DISCONNECTED:
			Serial.printf("[WSc] Disconnected!\n");
			break;
		case WStype_CONNECTED:
			Serial.printf("[WSc] Connected to url: %s\n", payload);

            Serial.printf("[WSc] stack free: %u bytes\n", uxTaskGetStackHighWaterMark(NULL));
			break;
		case WStype_TEXT:
			Serial.printf("[WSc] get text: %s\n", payload);

			// send message to server
			// webSocket.sendTXT("message here");
			break;
		case WStype_BIN:
			Serial.printf("[WSc] get binary length: %u\n", length);
			hexdump(payload, length);

			// send data to server
			// webSocket.sendBIN(payload, length);
			break;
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
				//Print item
				// for (int i = 0; i < item_size; i++) {
				// 	printf("%c", item[i]);
				// }
				// printf("\n");
				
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
			} else if (stop_requested) { // send text to backend to initiate next steps
				ws_client.sendTXT("STOP_STREAM");
				stop_requested = false;
				Serial.printf("[WSs] stack free: %u bytes\n", uxTaskGetStackHighWaterMark(NULL));
			}
		} else {
			vTaskDelay(pdMS_TO_TICKS(1)); // add delay in case ws not connected so we don't start core
		}
    }
}

void recordTask(void *parameter) {
	while(true) {
		M5.update();

		if (M5.BtnA.wasPressed())
		{
			enableMic();
			Serial.println("[REC] Started.");
		}

		if (M5.BtnA.isPressed())
		{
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
		}

		if (M5.BtnA.wasReleased())
		{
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

			// signal networkTask that recording session is finished
			stop_requested = true;

			// reset variables for next recording session
			calls = 0;
			activeBuffer = 0;
			Serial.println("[REC] Stopped.");
			Serial.printf("[REC] stack free: %u bytes\n", uxTaskGetStackHighWaterMark(NULL));
		}

		vTaskDelay(1); // add delay so cpu can switch off task
	}
}

void setup() {
	auto cfg = M5.config();
    M5.begin(cfg);

    Serial.begin(115200);

	Serial.println("Atom Echo initialised");

    Serial.println("Board ID: " + String(int(M5.getBoard())));

	//Create ring buffer
    buf_handle = xRingbufferCreate(32768, RINGBUF_TYPE_NOSPLIT);
    if (buf_handle == NULL) {
        printf("Failed to create ring buffer\n");
    }

    xTaskCreate(networkTask, "networkTask", 1024  * 6, NULL, 2, NULL);

	xTaskCreate(recordTask, "recordTask", 1024  * 6, NULL, 3, NULL);

	Serial.println("Hold button to record.");
}

void loop() {
	vTaskDelay(1); // add delay so cpu can switch off task
}