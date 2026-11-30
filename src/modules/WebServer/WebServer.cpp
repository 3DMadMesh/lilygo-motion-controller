#include "WebServer.h"
#include "../Configuration/Configuration.h"
#include "../PatternRunner/PatternRunner.h"
#include "../MotorController/MotorController.h"
#include "../LimitSwitch/LimitSwitch.h"
#include "../ClosedLoopController/ClosedLoopController.h"
#include "util.h"
#include "IconPng.h"
#include <Arduino.h>

// Global instance
WebServerClass webServer;

// Helper function to convert calibration state to string
static const char* getCalibrationStateString(CalibrationState state)
{
    switch (state)
    {
        case CAL_FINDING_MIN: return "Calibrating: Finding lower limit";
        case CAL_FINDING_MAX: return "Calibrating: Finding upper limit";
        case CAL_COMPLETE: return "Calibration complete";
        default: return "Idle";
    }
}

// DebugBuffer implementation
DebugBuffer::DebugBuffer() : head(0), tail(0), full(false) {}

void DebugBuffer::add(const String &message)
{
    buffer[head] = message;
    head = (head + 1) % DEBUG_BUFFER_SIZE;

    if (full)
    {
        tail = (tail + 1) % DEBUG_BUFFER_SIZE;
    }

    if (head == tail)
    {
        full = true;
    }
}

void DebugBuffer::sendHistoryTo(AsyncWebSocketClient *client)
{
    if (isEmpty())
    {
        return;
    }

    int start = full ? tail : 0;
    int end = head;

    for (int i = start; i != end; i = (i + 1) % DEBUG_BUFFER_SIZE)
    {
        client->text(buffer[i]);
    }
}

bool DebugBuffer::isEmpty() const
{
    return (!full && (head == tail));
}

// Global function for util.cpp weak linkage
void broadcastDebugMessage(const String &message)
{
    webServer.broadcastDebugMessage(message);
}

WebServerClass::WebServerClass() : server(80), ws("/ws"), debugWs("/debug"), initialized(false)
{
    lastPositionBroadcast = 0;
    lastStatusBroadcast = 0;
    wasMovingLastUpdate = false;
    lastIdlePosition = 0;
    lastPatternState = 0;
    sharedSpeed = 0;
    sharedTarget = 0;
    hasSharedTarget = false;
}

bool WebServerClass::begin()
{
    constexpr const char *SGN = "WebServerClass::begin()";
    LOG_INFO("Initializing Web Server...");

    // Initialize SPIFFS first
    if (!setupSPIFFS())
    {
        LOG_WARN("SPIFFS initialization failed");
        return false;
    }

    // Configure WiFiManager
    wm.setConfigPortalTimeout(30); // 3 minutes timeout

    // Try to connect to saved WiFi or start config portal
    if (!wm.autoConnect("LilyGo-MotionController"))
    {
        LOG_WARN("Failed to connect to WiFi");
        return false;
    }

    LOG_INFO("Connected to WiFi! IP: %s", WiFi.localIP().toString().c_str());

    // Setup mDNS
    if (!setupMDNS())
    {
        LOG_WARN("mDNS setup failed, device won't be accessible via hostname");
    }

    // Setup web server routes and WebSockets
    setupRoutes();
    setupWebSocket();
    setupDebugWebSocket();

    // Initialize ElegantOTA
    ElegantOTA.begin(&server);
    ElegantOTA.setAutoReboot(true); // Handle reboots manually

    // Start the server
    server.begin();
    LOG_INFO("Web server started. URLs: http://%s/ and http://%s.local/", WiFi.localIP().toString().c_str(), DEVICE_HOSTNAME);

    initialized = true;
    return true;
}

bool WebServerClass::setupSPIFFS()
{
    if (!SPIFFS.begin(true))
    {
        LOG_WARN("An Error has occurred while mounting SPIFFS");
        return false;
    }

    LOG_INFO("SPIFFS mounted successfully");
    return true;
}

void WebServerClass::setupRoutes()
{
    // Serve static files from SPIFFS with cache control
    // HTML: no-cache (always revalidate to get latest version)
    // Hashed assets (JS/CSS): cache for 1 year (immutable due to content hash in filename)
    server.serveStatic("/", SPIFFS, "/")
        .setDefaultFile("index.html")
        .setCacheControl("no-cache, no-store, must-revalidate");

    // Home screen icon, served from flash (doesn't fit in SPIFFS)
    server.on("/icon.png", HTTP_GET, [](AsyncWebServerRequest *request)
              {
        AsyncWebServerResponse *response = request->beginResponse(200, "image/png", ICON_PNG, ICON_PNG_LEN);
        response->addHeader("Cache-Control", "public, max-age=604800");
        request->send(response); });

    // Read-only REST API endpoints (monitoring/debugging only)
    // For control operations, use WebSocket interface at /ws
    server.on("/api/status", HTTP_GET, [this](AsyncWebServerRequest *request)
              { handleAPI(request); });

    server.on("/api/config", HTTP_GET, [this](AsyncWebServerRequest *request)
              {
        JsonDocument doc;
        doc["maxSpeed"] = config.getMaxSpeed();
        doc["acceleration"] = config.getAcceleration();
        doc["minLimit"] = config.getMinLimit();
        doc["maxLimit"] = config.getMaxLimit();
        doc["freewheelAfterMove"] = config.getFreewheelAfterMove();
        doc["calibrationSpeed"] = config.getCalibrationSpeed();
        doc["calibrationDirectDrive"] = config.getCalibrationDirectDrive();
        doc["motorCurrent"] = config.getMotorCurrent();
        doc["encoderFitted"] = config.getEncoderFitted();

        String response;
        serializeJson(doc, response);
        request->send(200, "application/json", response); });
}

void WebServerClass::setupWebSocket()
{
    ws.onEvent([this](AsyncWebSocket *server, AsyncWebSocketClient *client,
                      AwsEventType type, void *arg, uint8_t *data, size_t len)
               { onWebSocketEvent(server, client, type, arg, data, len); });

    server.addHandler(&ws);
}

void WebServerClass::setupDebugWebSocket()
{
    debugWs.onEvent([this](AsyncWebSocket *server, AsyncWebSocketClient *client,
                           AwsEventType type, void *arg, uint8_t *data, size_t len)
                    { onDebugWebSocketEvent(server, client, type, arg, data, len); });

    server.addHandler(&debugWs);
}

bool WebServerClass::setupMDNS()
{
    esp_err_t err = mdns_init();
    if (err)
    {
        LOG_ERROR("mDNS Init failed: %d", err);
        return false;
    }

    mdns_hostname_set(DEVICE_HOSTNAME);
    mdns_instance_name_set(DEVICE_NAME);
    mdns_service_add(DEVICE_HOSTNAME, "_http", "_tcp", 80, NULL, 0);

    LOG_INFO("mDNS initialized. Device accessible at http://%s.local/", DEVICE_HOSTNAME);
    return true;
}

void WebServerClass::onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
                                      AwsEventType type, void *arg, uint8_t *data, size_t len)
{
    switch (type)
    {
    case WS_EVT_CONNECT:
        LOG_INFO("WebSocket client #%u connected from %s", client->id(), client->remoteIP().toString().c_str());
        // Send current status to new client
        broadcastStatus();
        broadcastProgram();
        break;

    case WS_EVT_DISCONNECT:
        LOG_INFO("WebSocket client #%u disconnected", client->id());

        // Limits don't bound a jog yet, so don't let it outlive whoever is holding the button
        if (!motorController.isCalibrated() && !motorController.isCalibrating() && motorController.isMoving())
        {
            motorController.jogStop();
        }
        break;

    case WS_EVT_DATA:
        handleWebSocketMessage(arg, data, len);
        break;

    case WS_EVT_PONG:
    case WS_EVT_ERROR:
        break;
    }
}

// Command handler implementations
void WebServerClass::handleSetSpeedCommand(JsonDocument& doc)
{
    if (doc["speed"].is<long>())
    {
        sharedSpeed = constrain(doc["speed"].as<long>(), MotorController::MIN_SPEED, MotorController::MAX_SPEED);
        broadcastStatus();
    }
}

void WebServerClass::handleCycleCommand(JsonDocument& doc)
{
    bool hasSpeed = doc["speed"].is<int>() || doc["speed"].is<float>() || doc["speed"].is<double>();
    if (!doc["count"].is<int>() || !hasSpeed)
    {
        reportCommandResult("Invalid cycle parameters");
        return;
    }

    reportCommandResult(patternRunner.startCycles(doc["count"].as<int>(), doc["speed"].as<int>()));
    broadcastStatus();
    lastPositionBroadcast = millis();
    lastStatusBroadcast = millis();
}

void WebServerClass::handleRunPatternCommand(JsonDocument& doc)
{
    if (!doc["index"].is<int>())
    {
        reportCommandResult("Invalid pattern");
        return;
    }

    reportCommandResult(patternRunner.startPattern(doc["index"].as<int>()));
    broadcastStatus();
    lastPositionBroadcast = millis();
    lastStatusBroadcast = millis();
}

void WebServerClass::handleSetProgramCommand(JsonDocument& doc)
{
    const char *error = doc["program"].isNull() ? patternRunner.resetProgram()
                                                : patternRunner.setProgram(doc["program"].as<JsonVariantConst>());
    reportCommandResult(error);
    if (!error)
    {
        broadcastProgram();
    }
}

void WebServerClass::handleMoveCommand(JsonDocument& doc)
{
    if (!motorController.isCalibrated())
    {
        ws.textAll("{\"type\":\"error\",\"message\":\"Cannot move: calibration required\"}");
        return;
    }

    // Support both int and float for speed (JavaScript sends numbers as float)
    bool hasPosition = doc["position"].is<long>();
    bool hasSpeed = doc["speed"].is<int>() || doc["speed"].is<float>() || doc["speed"].is<double>();

    if (hasPosition && hasSpeed)
    {
        long position = constrain(doc["position"].as<long>(), config.getMinLimit(), config.getMaxLimit());
        int speed = doc["speed"].as<int>(); // Convert to int regardless of source type

        if (!motorController.isEmergencyStopActive())
        {
            LOG_INFO("Move command: position=%ld, speed=%d", position, speed);
            motorController.moveTo(position, speed);
            sharedTarget = position;
            hasSharedTarget = true;

            // Immediate status broadcast on movement start
            broadcastStatus();
            lastPositionBroadcast = millis();
            lastStatusBroadcast = millis();
        }
        else
        {
            ws.textAll("{\"error\":\"limit switch triggered\"}");
        }
    }
    else
    {
        LOG_WARN("Invalid move command - position: %s, speed: %s",
                 hasPosition ? "ok" : "missing",
                 hasSpeed ? "ok" : "missing");
        ws.textAll("{\"type\":\"error\",\"message\":\"Invalid move parameters\"}");
    }
}

void WebServerClass::handleJogStartCommand(JsonDocument& doc)
{
    bool hasDirection = doc["direction"].is<const char *>() || doc["direction"].is<String>();
    bool hasSpeed = doc["speed"].is<int>() || doc["speed"].is<float>() || doc["speed"].is<double>();

    if (hasDirection && hasSpeed)
    {
        String direction = doc["direction"].as<String>();
        int jogSpeed = doc["speed"].as<int>();

        if (!motorController.isCalibrated())
        {
            reportCommandResult(motorController.jogUncalibrated(direction == "forward", jogSpeed));
            return;
        }

        if (!motorController.isEmergencyStopActive())
        {
            if (direction == "forward")
            {
                long targetPosition = config.getMaxLimit();
                motorController.moveTo(targetPosition, jogSpeed);
                LOG_INFO("Jog started: forward to %ld at speed %d", targetPosition, jogSpeed);
            }
            else if (direction == "backward")
            {
                long targetPosition = config.getMinLimit();
                motorController.moveTo(targetPosition, jogSpeed);
                LOG_INFO("Jog started: backward to %ld at speed %d", targetPosition, jogSpeed);
            }

            broadcastStatus();
            lastPositionBroadcast = millis();
            lastStatusBroadcast = millis();
        }
        else
        {
            ws.textAll("{\"type\":\"error\",\"message\":\"Cannot jog: limit or emergency stop active\"}");
        }
    }
    else
    {
        LOG_WARN("Invalid jogStart command - direction: %s, speed: %s",
                 hasDirection ? "ok" : "missing",
                 hasSpeed ? "ok" : "missing");
        ws.textAll("{\"type\":\"error\",\"message\":\"Invalid jog parameters\"}");
    }
}

void WebServerClass::handleJogStopCommand(JsonDocument& doc)
{
    motorController.jogStop();
    LOG_INFO("Jog stopped");
    broadcastStatus();
}

void WebServerClass::handleEmergencyStopCommand(JsonDocument& doc)
{
    motorController.emergencyStop();
    LOG_WARN("Emergency stop triggered");
    broadcastStatus();
}

void WebServerClass::handleResetCommand(JsonDocument& doc)
{
    minLimitSwitch.clearTrigger();
    maxLimitSwitch.clearTrigger();
    motorController.clearEmergencyStop();
    LOG_INFO("System reset");
    broadcastStatus();
}

void WebServerClass::handleStatusCommand(JsonDocument& doc)
{
    broadcastStatus();
}

void WebServerClass::handleGetConfigCommand(JsonDocument& doc)
{
    broadcastConfig();
}

void WebServerClass::handleSetConfigCommand(JsonDocument& doc)
{
    bool updated = false;

    if (doc["maxSpeed"].is<long>())
    {
        config.setMaxSpeed(doc["maxSpeed"]);
        motorController.setMaxSpeed(doc["maxSpeed"]);
        updated = true;
    }

    if (doc["acceleration"].is<long>())
    {
        config.setAcceleration(doc["acceleration"]);
        motorController.setAcceleration(doc["acceleration"]);
        updated = true;
    }

    if (doc["minLimit"].is<long>())
    {
        config.setLimitPos1(doc["minLimit"]);
        updated = true;
    }

    if (doc["maxLimit"].is<long>())
    {
        config.setLimitPos2(doc["maxLimit"]);
        updated = true;
    }

    if (doc["freewheelAfterMove"].is<bool>())
    {
        config.setFreewheelAfterMove(doc["freewheelAfterMove"]);
        motorController.applyFreewheelSetting();
        updated = true;
    }

    if (doc["calibrationSpeed"].is<long>())
    {
        config.setCalibrationSpeed(doc["calibrationSpeed"]);
        updated = true;
    }

    if (doc["motorCurrent"].is<long>())
    {
        motorController.setMotorCurrent(doc["motorCurrent"]);
        updated = true;
    }

    if (doc["encoderFitted"].is<bool>())
    {
        config.setEncoderFitted(doc["encoderFitted"]);
        updated = true;
    }

    if (doc["calibrationDirectDrive"].is<bool>())
    {
        config.setCalibrationDirectDrive(doc["calibrationDirectDrive"]);
        updated = true;
    }

    if (updated)
    {
        config.saveConfiguration();
        ws.textAll("{\"type\":\"configUpdated\",\"status\":\"success\"}");
        broadcastConfig(); // Broadcast updated config to all clients
    }
    else
    {
        ws.textAll("{\"type\":\"error\",\"message\":\"Invalid configuration parameters\"}");
    }
}

void WebServerClass::handleCalibrateCommand(JsonDocument& doc)
{
    if (!motorController.isEmergencyStopActive())
    {
        motorController.startCalibration();
        LOG_INFO("Calibration initiated via WebSocket");
        broadcastStatus();
    }
    else
    {
        ws.textAll("{\"type\":\"error\",\"message\":\"Cannot calibrate: emergency stop active\"}");
    }
}

void WebServerClass::reportCommandResult(const char *error)
{
    if (error)
    {
        JsonDocument doc;
        doc["type"] = "error";
        doc["message"] = error;

        String message;
        serializeJson(doc, message);
        ws.textAll(message);
        return;
    }

    broadcastStatus();
    broadcastConfig();
}

void WebServerClass::handleWebSocketMessage(void *arg, uint8_t *data, size_t len)
{
    AwsFrameInfo *info = (AwsFrameInfo *)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT)
    {
        data[len] = 0; // Null terminate

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, (char *)data);

        if (error)
        {
            LOG_ERROR("WebSocket JSON parse error: %s", error.c_str());
            return;
        }

        LOG_DEBUG("WebSocket raw data received: %s", (char *)data);

        // Extract command field
        String command;
        if (doc["command"].is<const char *>() || doc["command"].is<String>())
        {
            command = doc["command"].as<String>();
        }
        else
        {
            LOG_WARN("WebSocket message missing 'command' field");
            return;
        }

        LOG_INFO("Processing WebSocket command: %s", command.c_str());

        // Dispatch table: maps command names to handler methods
        // NOTE: We have two stop variants:
        //   - "jogStop" = gentle stop without emergency flag (for ending jog operations)
        //   - "emergencyStop" = full emergency stop with flag that requires manual reset
        // There is intentionally NO generic "stop" command to avoid ambiguity.

        if (command == "move")
        {
            handleMoveCommand(doc);
        }
        else if (command == "jogStart")
        {
            handleJogStartCommand(doc);
        }
        else if (command == "cycle")
        {
            handleCycleCommand(doc);
        }
        else if (command == "runPattern")
        {
            handleRunPatternCommand(doc);
        }
        else if (command == "getProgram")
        {
            broadcastProgram();
        }
        else if (command == "setProgram")
        {
            handleSetProgramCommand(doc);
        }
        else if (command == "setSpeed")
        {
            handleSetSpeedCommand(doc);
        }
        else if (command == "jogStop")
        {
            handleJogStopCommand(doc);
        }
        else if (command == "emergencyStop")
        {
            handleEmergencyStopCommand(doc);
        }
        else if (command == "reset")
        {
            handleResetCommand(doc);
        }
        else if (command == "status")
        {
            handleStatusCommand(doc);
        }
        else if (command == "getConfig")
        {
            handleGetConfigCommand(doc);
        }
        else if (command == "setConfig")
        {
            handleSetConfigCommand(doc);
        }
        else if (command == "calibrate")
        {
            handleCalibrateCommand(doc);
        }
        else if (command == "setMinHere")
        {
            reportCommandResult(motorController.setMinHere());
        }
        else if (command == "setMaxHere")
        {
            reportCommandResult(motorController.setMaxHere());
        }
        else
        {
            LOG_WARN("Unknown WebSocket command: %s", command.c_str());
            ws.textAll("{\"type\":\"error\",\"message\":\"Unknown command\"}");
        }
    }
}

void WebServerClass::handleAPI(AsyncWebServerRequest *request)
{
    JsonDocument doc;
    doc["position"] = motorController.getCurrentPosition();
    doc["isMoving"] = motorController.isMoving();
    doc["emergencyStop"] = motorController.isEmergencyStopActive();
    doc["limitSwitches"]["min"] = minLimitSwitch.isPressed();
    doc["limitSwitches"]["max"] = maxLimitSwitch.isPressed();
    doc["tmcUartAddress"] = motorController.getTmcUartAddress();
    doc["tmcVersion"] = motorController.getTmcVersion();

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
}

// Broadcast full motor status to all connected WebSocket clients
// Usage: Called on state changes (movement start/stop, emergency stop, limit triggers)
// Frequency: ~2Hz during movement (500ms interval), on-demand for events
// Payload: Complete status including position, movement state, emergency stop, limit switches
void WebServerClass::broadcastStatus()
{
    if (!initialized)
        return;

    JsonDocument doc;
    doc["type"] = "status";
    doc["position"] = motorController.getCurrentPosition();
    doc["isMoving"] = motorController.isMoving();
    doc["emergencyStop"] = motorController.isEmergencyStopActive();
    doc["limitSwitches"]["min"] = minLimitSwitch.isPressed();
    doc["limitSwitches"]["max"] = maxLimitSwitch.isPressed();
    doc["isCalibrating"] = motorController.isCalibrating();
    doc["isCalibrated"] = motorController.isCalibrated();
    doc["isManualMinSet"] = motorController.isManualMinSet();
    doc["calibrationState"] = getCalibrationStateString(motorController.getCalibrationState());
    doc["encoderFitted"] = config.getEncoderFitted();
    doc["encoderPosition"] = closedLoopController.getEncoderPositionSteps();
    doc["encoderMagnetDetected"] = closedLoopController.isMagnetDetected();
    doc["positionError"] = closedLoopController.getPositionError();
    doc["stallCount"] = closedLoopController.getStallCount();
    doc["lastStallSpeed"] = closedLoopController.getLastStallSpeed();
    doc["driverFaults"] = closedLoopController.getDriverFaults();
    doc["pattern"] = patternRunner.getName();
    doc["patternRound"] = patternRunner.getRound();
    doc["patternRepeat"] = patternRunner.getRepeat();
    if (sharedSpeed > 0)
        doc["speed"] = sharedSpeed;
    if (hasSharedTarget)
        doc["targetPosition"] = sharedTarget;

    String message;
    serializeJson(doc, message);
    ws.textAll(message);
}

// Broadcast motor configuration to all connected WebSocket clients
// Usage: Called after configuration changes (setConfig command, limit position updates)
// Frequency: On-demand only (configuration changes are infrequent)
// Payload: Motor parameters (maxSpeed, acceleration, limits, TMC mode)
// Presets and patterns, sent on connect and after a change
void WebServerClass::broadcastProgram()
{
    if (!initialized)
        return;

    JsonDocument doc;
    doc["type"] = "program";
    patternRunner.toJson(doc["program"].to<JsonObject>());

    String message;
    serializeJson(doc, message);
    ws.textAll(message);
}

void WebServerClass::broadcastConfig()
{
    if (!initialized)
        return;

    JsonDocument doc;
    doc["type"] = "config";
    doc["maxSpeed"] = config.getMaxSpeed();
    doc["acceleration"] = config.getAcceleration();
    doc["minLimit"] = config.getMinLimit();
    doc["maxLimit"] = config.getMaxLimit();
    doc["freewheelAfterMove"] = config.getFreewheelAfterMove();
    doc["calibrationSpeed"] = config.getCalibrationSpeed();
    doc["calibrationDirectDrive"] = config.getCalibrationDirectDrive();
    doc["motorCurrent"] = config.getMotorCurrent();
    doc["encoderFitted"] = config.getEncoderFitted();

    String message;
    serializeJson(doc, message);
    ws.textAll(message);
}

// Broadcast position-only update to all connected WebSocket clients
// Usage: High-frequency position updates during active movement
// Frequency: ~10Hz during movement (100ms interval)
// Payload: Position ONLY - intentionally minimal for reduced bandwidth
// Note: This is kept separate from broadcastStatus() because we need frequent position
//       updates during movement, but don't want to send the full status payload (with
//       emergency stop flags, limit switches, etc.) 10 times per second. Use this for
//       smooth real-time position tracking, use broadcastStatus() for state changes.
void WebServerClass::broadcastPosition(long position)
{
    if (!initialized)
        return;

    JsonDocument doc;
    doc["type"] = "position";
    doc["position"] = position;

    String message;
    serializeJson(doc, message);
    ws.textAll(message);
}

void WebServerClass::onDebugWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
                                           AwsEventType type, void *arg, uint8_t *data, size_t len)
{
    switch (type)
    {
    case WS_EVT_CONNECT:
        LOG_INFO("Debug WebSocket client #%u connected from %s", client->id(), client->remoteIP().toString().c_str());
        break;

    case WS_EVT_DISCONNECT:
        LOG_INFO("Debug WebSocket client #%u disconnected", client->id());
        break;

    case WS_EVT_DATA:
        // Debug WebSocket is read-only, ignore incoming messages
        break;

    case WS_EVT_PONG:
    case WS_EVT_ERROR:
        break;
    }
}

void WebServerClass::broadcastDebugMessage(const String &message)
{
    // Skip circular buffer entirely to prevent flooding
    // debugBuffer.add(message);

    // Simple real-time broadcast only
    if (debugWs.count() > 0)
    {
        debugWs.textAll(message);
    }
}

void WebServerClass::update()
{
    if (!initialized)
        return;

    // Handle ElegantOTA
    ElegantOTA.loop();

    // Cleanup disconnected WebSocket clients
    ws.cleanupClients();
    debugWs.cleanupClients();

    // Automatic status broadcasting during movement
    // Only broadcast if actually moving (not stopped by emergency stop)
    bool isCurrentlyMoving = motorController.isMoving() && !motorController.isEmergencyStopActive();
    unsigned long currentMillis = millis();

    // A pattern starts, ends and begins each round while stopped between moves
    uint32_t patternState = (patternRunner.isRunning() << 16) | (patternRunner.getGeneration() << 8) |
                            patternRunner.getRound();
    if (patternState != lastPatternState)
    {
        lastPatternState = patternState;
        broadcastStatus();
    }

    if (isCurrentlyMoving)
    {
        // Send position updates every 100ms during movement
        if (currentMillis - lastPositionBroadcast >= POSITION_BROADCAST_INTERVAL_MS)
        {
            LOG_DEBUG("Broadcasting position update: %ld", motorController.getCurrentPosition());
            broadcastPosition(motorController.getCurrentPosition());
            lastPositionBroadcast = currentMillis;
        }

        // Send full status every 500ms during movement
        if (currentMillis - lastStatusBroadcast >= STATUS_BROADCAST_INTERVAL_MS)
        {
            LOG_DEBUG("Broadcasting full status (movement active)");
            broadcastStatus();
            lastStatusBroadcast = currentMillis;
        }

        // Update movement tracking for next iteration
        wasMovingLastUpdate = true;
    }
    else if (wasMovingLastUpdate)
    {
        // Movement just completed - send final status
        LOG_INFO("Movement completed - sending final status");
        broadcastStatus();
        wasMovingLastUpdate = false;
    }
    else if (currentMillis - lastPositionBroadcast >= POSITION_BROADCAST_INTERVAL_MS)
    {
        // Motor idle - position still changes when the shaft is turned by hand
        long position = motorController.getCurrentPosition();
        if (position != lastIdlePosition)
        {
            broadcastPosition(position);
            lastIdlePosition = position;
        }
        lastPositionBroadcast = currentMillis;
    }
}

// Global helper function for limit switch callbacks
void broadcastStatusFromLimitSwitch()
{
    webServer.broadcastStatus();
    webServer.broadcastConfig();
}