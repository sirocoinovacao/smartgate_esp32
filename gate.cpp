/*
* ESP32-S3 Garage Door Controller with W5500 Ethernet
*
* Features:
* - Secure HTTP server for remote control
* - JSON API with authentication
* - Door state monitoring (OPEN / CLOSED / MOVING / ERROR)
* - Distinction between hardware signal levels and logical states
* - Safety checks to prevent conflicting commands
* - In-memory logging system with /logs endpoint
* - Manual wraparound for log buffer (no % operator)
* - Manual endpoints /lo and /le for direct output control
*
* ------------------------------
* HARDWARE SIGNAL INTERPRETATION
*
* The input signals (FA, FC) are connected through an interface board
* with optocouplers and LEDs. Although the sensors themselves are
* ACTIVE LOW (they pull to GND when triggered), the interface board
* INVERTS these signals so that:
*
*     LED ON  → logic HIGH (3.3V) → sensor ACTIVE
*     LED OFF → logic LOW  (0V)   → sensor INACTIVE
*
* In other words: LEDs indicate the logical activation state.
*
* ------------------------------
* Logical interpretation used in software:
*
*     FA=HIGH, FC=LOW   → OPEN      (door fully open)
*     FA=LOW,  FC=HIGH  → CLOSED    (door fully closed)
*     FA=LOW  && FC=LOW → MOVING    (door between positions)
*     FA=HIGH && FC=HIGH→ ERROR     (both active — invalid)
*
* ------------------------------
* HTTP Endpoints:
* - GET  /status : Returns current door state
* - GET  /logs   : Returns recent logs
* - POST /open   : Executes logical open command based on sensors
* - POST /lo     : Manually triggers LO for 2 seconds
* - POST /le     : Manually triggers LE for 2 seconds
*/

#include <SPI.h>
#include <Ethernet.h>
#include <ArduinoJson.h>

// ---------------- Forward Declarations ----------------
void logMessage(const char* msg);
void handleLogsRequest(EthernetClient &client);
void handleStatusRequest(EthernetClient &client);
void handleOpenRequest(EthernetClient &client, const char* postData);
void sendHTTPResponse(EthernetClient &client, int code, const char* content);

// ---------------- Configuration ----------------

// Buffer sizes
#define REQ_BUFFER_SIZE 512
#define JSON_BUFFER_SIZE 200

// System Configuration
const char SECRET_TOKEN[] = "abracadabra";
uint8_t mac[] = {0xDA, 0x47, 0x2C, 0x1E, 0xF8, 0xB3};
const IPAddress ip(172, 29, 0, 5);
const IPAddress gateway(172, 29, 0, 253);
const IPAddress subnet(255, 255, 255, 0);
const IPAddress dns(172, 29, 101, 31);

// W5500 Pin Definitions
const uint8_t W5500_CS_PIN   = 14;
const uint8_t W5500_RST_PIN  = 9;
const uint8_t W5500_SCK_PIN  = 13;
const uint8_t W5500_MISO_PIN = 12;
const uint8_t W5500_MOSI_PIN = 11;

// Door I/O Assignments
const uint8_t PIN_FA = 17;
const uint8_t PIN_FC = 16;
const uint8_t PIN_LO = 15;
const uint8_t PIN_LE = 18;

// System Parameters
const uint16_t SERVER_PORT = 8080;
const uint16_t CONNECTION_TIMEOUT = 5000;
const uint8_t  MAX_CONNECTIONS = 3;

// Pulse durations
const uint16_t PULSE_LO_MS = 500;
const uint16_t PULSE_LE_MS = 2000;
const uint16_t MANUAL_PULSE_LO_MS = 2000;
const uint16_t MANUAL_PULSE_LE_MS = 2000;

// Logging system
#define LOG_BUFFER_SIZE 50
#define LOG_ENTRY_MAX_LEN 64

char logBuffer[LOG_BUFFER_SIZE][LOG_ENTRY_MAX_LEN];
uint32_t logIndex = 0;

// ---------------- Globals ----------------
uint8_t activeConnections = 0;
unsigned long lastConnectionTime = 0;
EthernetServer server(SERVER_PORT);

enum DoorState { OPEN, CLOSED, MOVING, ERROR };
DoorState currentState = ERROR;

// ---------------- Logging ----------------

void logMessage(const char* msg) {
    Serial.println(msg);
    strncpy(logBuffer[logIndex], msg, LOG_ENTRY_MAX_LEN - 1);
    logBuffer[logIndex][LOG_ENTRY_MAX_LEN - 1] = '\0';
    logIndex++;
    if (logIndex >= LOG_BUFFER_SIZE) logIndex = 0;
}

// ---------------- Door logic ----------------

DoorState getDoorState() {
    int fa = digitalRead(PIN_FA);
    int fc = digitalRead(PIN_FC);

    if (fa == HIGH && fc == LOW)  return OPEN;
    if (fa == LOW  && fc == HIGH) return CLOSED;
    if (fa == LOW  && fc == LOW)  return MOVING;
    return ERROR;
}

const char* doorStateToString(DoorState s) {
    switch (s) {
        case OPEN:   return "OPEN";
        case CLOSED: return "CLOSED";
        case MOVING: return "MOVING";
        default:     return "ERROR";
    }
}

void pulseOutput(uint8_t pin, uint16_t duration_ms) {
    digitalWrite(pin, HIGH);
    delay(duration_ms);
    digitalWrite(pin, LOW);
}

// ---------------- HTTP Handlers ----------------

void handleLogsRequest(EthernetClient &client) {
    String response = "{\n  \"logs\": [\n";
    bool first = true;

    for (uint32_t i = 0; i < LOG_BUFFER_SIZE; i++) {
        uint32_t idx = logIndex + i;
        if (idx >= LOG_BUFFER_SIZE) idx -= LOG_BUFFER_SIZE;

        if (logBuffer[idx][0] != '\0') {
            if (!first) response += ",\n";
            response += "    \"";
            response += logBuffer[idx];
            response += "\"";
            first = false;
        }
    }

    response += "\n  ]\n}\n";
    sendHTTPResponse(client, 200, response.c_str());
}

void handleStatusRequest(EthernetClient &client) {
    DoorState state = getDoorState();
    const char* status = doorStateToString(state);
    char response[JSON_BUFFER_SIZE];
    snprintf(response, sizeof(response), "{\"status\":\"%s\"}", status);
    sendHTTPResponse(client, 200, response);
}

void handleOpenRequest(EthernetClient &client, const char* postData) {
    StaticJsonDocument<JSON_BUFFER_SIZE> doc;
    DeserializationError jsonError = deserializeJson(doc, postData);
    if (jsonError) {
        sendHTTPResponse(client, 400, "{\"status\":\"error\",\"message\":\"Invalid JSON\"}");
        logMessage("Error: Invalid JSON in POST");
        return;
    }

    if (!doc["secret"].is<const char*>()) {
        sendHTTPResponse(client, 400, "{\"status\":\"error\",\"message\":\"Secret must be string\"}");
        logMessage("Error: Secret is not a string");
        return;
    }

    const char* secret = doc["secret"];
    if (!secret || strcmp(secret, SECRET_TOKEN) != 0) {
        sendHTTPResponse(client, 401, "{\"status\":\"error\",\"message\":\"Unauthorized\"}");
        logMessage("Error: Unauthorized attempt");
        return;
    }

    const char* command = NULL;
    if (doc.containsKey("command") && doc["command"].is<const char*>()) {
        command = doc["command"];
    }

    if (command && strcmp(command, "LO") == 0) {
        pulseOutput(PIN_LO, MANUAL_PULSE_LO_MS);
        logMessage("Command executed: LO (manual 2s pulse)");
        sendHTTPResponse(client, 200, "{\"status\":\"success\"}");
        return;
    } else if (command && strcmp(command, "LE") == 0) {
        pulseOutput(PIN_LE, MANUAL_PULSE_LE_MS);
        logMessage("Command executed: LE (manual 2s pulse)");
        sendHTTPResponse(client, 200, "{\"status\":\"success\"}");
        return;
    }

    DoorState state = getDoorState();
    if (state == CLOSED) {
        pulseOutput(PIN_LO, PULSE_LO_MS);
        logMessage("Command executed: LO (CLOSED -> opening)");
    } else if (state == OPEN || state == MOVING) {
        pulseOutput(PIN_LE, PULSE_LE_MS);
        logMessage("Command executed: LE (OPEN or MOVING -> photocell cut)");
    } else {
        sendHTTPResponse(client, 500, "{\"status\":\"error\",\"message\":\"Invalid sensor state\"}");
        logMessage("Error: Command aborted due to ERROR state");
        return;
    }

    sendHTTPResponse(client, 200, "{\"status\":\"success\"}");
}

void sendHTTPResponse(EthernetClient &client, int code, const char* content) {
   client.print("HTTP/1.1 ");
   client.print(code);
   client.println(code == 200 ? " OK" :
                 code == 400 ? " Bad Request" :
                 code == 401 ? " Unauthorized" :
                 code == 404 ? " Not Found" :
                 code == 423 ? " Locked" : " Internal Server Error");
   client.println("Content-Type: application/json");
   client.println("Connection: close");
   client.println();
   client.println(content);
   client.flush();
}

// ---------------- HTTP Listener ----------------

void listenForHTTPRequests() {
    if (activeConnections >= MAX_CONNECTIONS) return;
    EthernetClient client = server.available();
    if (!client) return;

    activeConnections++;
    lastConnectionTime = millis();

    char requestBuffer[REQ_BUFFER_SIZE] = {0};
    char postBuffer[JSON_BUFFER_SIZE] = {0};
    bool isPost = false;
    int contentLength = 0;
    int bytesRead = 0;

    while (client.connected() && bytesRead < REQ_BUFFER_SIZE - 1) {
        if (client.available()) {
            char c = client.read();
            requestBuffer[bytesRead++] = c;
            requestBuffer[bytesRead] = '\0';
            if (strstr(requestBuffer, "\r\n\r\n") != NULL) {
                if (strstr(requestBuffer, "POST") != NULL) {
                    isPost = true;
                    char* clHeader = strstr(requestBuffer, "Content-Length:");
                    if (clHeader) {
                        contentLength = atoi(clHeader + 16);
                        contentLength = min(contentLength, JSON_BUFFER_SIZE - 1);
                    }
                }
                break;
            }
        } else delay(10);
    }

    if (isPost && contentLength > 0) {
        bytesRead = 0;
        unsigned long postStart = millis();
        while (bytesRead < contentLength && (millis() - postStart) < 2000) {
            if (client.available()) {
                postBuffer[bytesRead++] = client.read();
            }
        }
        postBuffer[bytesRead] = '\0';
    }

    if (strstr(requestBuffer, "GET /status")) handleStatusRequest(client);
    else if (strstr(requestBuffer, "POST /open")) handleOpenRequest(client, postBuffer);
    else if (strstr(requestBuffer, "POST /lo")) handleOpenRequest(client, postBuffer);
    else if (strstr(requestBuffer, "POST /le")) handleOpenRequest(client, postBuffer);
    else if (strstr(requestBuffer, "GET /logs")) handleLogsRequest(client);
    else {
        sendHTTPResponse(client, 404, "{\"status\":\"error\",\"message\":\"Not found\"}");
        logMessage("Warning: Unknown endpoint requested");
    }

    client.stop();
    activeConnections--;
}

// ---------------- Setup & Loop ----------------

void setup() {
    Serial.begin(115200);
    logMessage("Initializing Garage Door Controller...");

    pinMode(PIN_FA, INPUT_PULLUP);
    pinMode(PIN_FC, INPUT_PULLUP);
    pinMode(PIN_LO, OUTPUT);
    pinMode(PIN_LE, OUTPUT);
    digitalWrite(PIN_LO, LOW);
    digitalWrite(PIN_LE, LOW);

    pinMode(W5500_RST_PIN, OUTPUT);
    digitalWrite(W5500_RST_PIN, LOW);
    delay(100);
    digitalWrite(W5500_RST_PIN, HIGH);
    delay(800);

    SPI.begin(W5500_SCK_PIN, W5500_MISO_PIN, W5500_MOSI_PIN);
    Ethernet.init(W5500_CS_PIN);
    Ethernet.setRetransmissionTimeout(2000);
    Ethernet.setRetransmissionCount(2);
    Ethernet.begin(mac, ip, dns, gateway, subnet);

    if (Ethernet.hardwareStatus() == EthernetNoHardware) {
        logMessage("ERROR: W5500 not detected!");
        while (true) delay(100);
    }

    server.begin();
    logMessage("HTTP server started");
}

void loop() {
    if (activeConnections > 0 && (millis() - lastConnectionTime) > CONNECTION_TIMEOUT) {
        activeConnections = 0;
        logMessage("Connection counter reset due to timeout");
    }

    DoorState newState = getDoorState();
    if (newState != currentState) {
        currentState = newState;
        logMessage((String("Door state changed to: ") + doorStateToString(newState)).c_str());
    }

    listenForHTTPRequests();
}
