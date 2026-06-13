// ========= CẤU HÌNH BLYNK (ĐẶT TRÊN CÙNG) =========
#define BLYNK_TEMPLATE_ID "TMPL6aoR6AhrU"       // Thay bằng ID của bạn
#define BLYNK_TEMPLATE_NAME "ESP32 Cảnh Báo" // Thay bằng Tên của bạn
#define BLYNK_AUTH_TOKEN "T-hsIAwG7lu2QTi-rM5skQ1J-Uskonsa"  // Thay bằng Token của bạn

#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include "WebSocketMCP.h"
#include <vector>
#include <DHT.h> 
#include <BlynkSimpleEsp32.h>
#include <ESP32Servo.h>       

// ========= CẤU HÌNH DHT11 & LED =========
#define DHTPIN 4          // Chân nối với DATA của DHT11
#define DHTTYPE DHT11     // Loại cảm biến DHT11
DHT dht(DHTPIN, DHTTYPE);

#define WARNING_LED_PIN 5 // Chân nối với đèn LED cảnh báo
float tempThreshold = 40.0; // Mức nhiệt độ cảnh báo ban đầu
unsigned long lastDhtRead = 0; // Biến lưu thời gian đọc DHT11 cuối cùng

// ========= CẤU HÌNH SERVO CỬA =========
#define SERVO_PIN 18 // Chân tín hiệu nối với SG90
Servo doorServo;
const int DOOR_CLOSE_ANGLE = 0;  // Góc đóng cửa (độ)
const int DOOR_OPEN_ANGLE = 90;  // Góc mở cửa (độ)

// ========= CẤU HÌNH QUẠT (RELAY) =========
#define FAN_PIN 19 // Chân tín hiệu nối với chân IN của Relay

// 🔥 CHÚ Ý RELAY: Nếu quạt chạy ngược (bấm Bật thì tắt, Tắt thì chạy),
// Hãy đảo lại HIGH thành LOW và LOW thành HIGH ở 2 dòng dưới đây:
#define RELAY_ON LOW     // Mức tín hiệu để Relay đóng (Quạt chạy)
#define RELAY_OFF HIGH   // Mức tín hiệu để Relay ngắt (Quạt tắt)

// ========= BUTTON =========
#define BOOT_PIN 0

// ========= OBJECT =========
WebServer server(80);
Preferences preferences;
WebSocketMCP mcpClient;

// ========= WIFI CONFIG =========
String wifi_ssid = "";
String wifi_pass = "";
String mcpEndpoint = "";

// ========= MODE & FLAGS =========
bool apMode = false;
bool isDoorOpen = false;         // Trạng thái cửa
bool isFanOn = false;            // Trạng thái quạt
bool hasSentTempAlert = false;   // Cờ gửi thông báo cho Chatbot

// ========= BUTTON =========
unsigned long buttonPressStart = 0;
bool buttonHolding = false;

// ========= WIFI STATE =========
unsigned long wifiLostTime = 0;

// ========= TOOL STRUCT =========
struct ToolConfig {
  String name;
  String desc;
  int pin;
};
std::vector<ToolConfig> tools;

// ========= NHẬN LỆNH TỪ BLYNK =========

// 1. Nhận lệnh điều khiển CỬA (V2)
BLYNK_WRITE(V2) {
  int pinValue = param.asInt();
  if (pinValue == 1) {
    doorServo.write(DOOR_OPEN_ANGLE);
    isDoorOpen = true;
  } else {
    doorServo.write(DOOR_CLOSE_ANGLE);
    isDoorOpen = false;
  }
  Serial.print("Blynk điều khiển CỬA: ");
  Serial.println(pinValue == 1 ? "MỞ" : "ĐÓNG");
}

// 2. Nhận lệnh điều khiển QUẠT QUA RELAY (V3)
BLYNK_WRITE(V3) {
  int pinValue = param.asInt();
  if (pinValue == 1) {
    digitalWrite(FAN_PIN, RELAY_ON); 
    isFanOn = true;
  } else {
    digitalWrite(FAN_PIN, RELAY_OFF); 
    isFanOn = false;
  }
  Serial.print("Blynk điều khiển QUẠT: ");
  Serial.println(pinValue == 1 ? "ON" : "OFF");
}

// 3. THÊM MỚI: Nhận lệnh Cài đặt nhiệt độ cảnh báo từ Blynk (V4)
BLYNK_WRITE(V4) {
  tempThreshold = param.asFloat(); // Lấy giá trị từ ứng dụng Blynk
  hasSentTempAlert = false;        // Reset cờ cảnh báo để hệ thống tính toán lại
  Serial.print("Blynk đã đặt lại ngưỡng nhiệt độ cảnh báo: ");
  Serial.println(tempThreshold);
}

// Khi ESP32 vừa kết nối thành công với máy chủ Blynk, đồng bộ dữ liệu V4 về ESP32
BLYNK_CONNECTED() {
  Blynk.syncVirtual(V4);
}

// ========= LOAD CONFIG =========
void loadConfig() {
  preferences.begin("config", true);
  wifi_ssid = preferences.getString("ssid", "");
  wifi_pass = preferences.getString("pass", "");
  mcpEndpoint = preferences.getString("mcp", "");
  String json = preferences.getString("tools", "[]");
  preferences.end();

  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, json)) return;
  
  tools.clear();
  for (JsonObject obj : doc.as<JsonArray>()) {
    ToolConfig t;
    t.name = obj["name"].as<String>();
    t.desc = obj["desc"].as<String>();
    t.pin = obj["pin"];
    pinMode(t.pin, OUTPUT);
    digitalWrite(t.pin, LOW);
    tools.push_back(t);
  }
}

// ========= SAVE CONFIG =========
void saveConfig(String ssid, String pass, String mcp, String toolsJson) {
  preferences.begin("config", false);
  preferences.putString("ssid", ssid);
  preferences.putString("pass", pass);
  preferences.putString("mcp", mcp);
  preferences.putString("tools", toolsJson);
  preferences.end();
}

// ========= MCP =========
void registerMcpTools() {
  for (auto &t : tools) {
    mcpClient.registerTool(
      t.name.c_str(),
      t.desc.c_str(),
      "{\"type\":\"object\",\"properties\":{\"state\":{\"type\":\"string\",\"enum\":[\"on\",\"off\"]}},\"required\":[\"state\"]}",
      [t](const String& args) {
        DynamicJsonDocument doc(256);
        if (deserializeJson(doc, args)) {
          return WebSocketMCP::ToolResponse("{\"success\":false}");
        }
  
        String state = doc["state"];
        digitalWrite(t.pin, state == "on" ? HIGH : LOW);
        return WebSocketMCP::ToolResponse("{\"success\":true}");
      }
    );
  }

  mcpClient.registerTool(
    "read_dht11",
    "Đọc nhiệt độ và độ ẩm hiện tại từ cảm biến DHT11",
    "{\"type\":\"object\",\"properties\":{}}",
    [](const String& args) {
      float h = dht.readHumidity();
      float t = dht.readTemperature();
      
      if (isnan(h) || isnan(t)) {
         return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Không thể đọc dữ liệu từ cảm biến\"}");
      }
  
      String res = "{\"success\":true,\"temperature\":" + String(t) + ",\"humidity\":" + String(h) + ",\"current_threshold\":" + String(tempThreshold) + "}";
      return WebSocketMCP::ToolResponse(res);
    }
  );

  mcpClient.registerTool(
    "set_temp_warning",
    "Cài đặt mức nhiệt độ cảnh báo để tự động bật đèn LED",
    "{\"type\":\"object\",\"properties\":{\"threshold\":{\"type\":\"number\",\"description\":\"Mức nhiệt độ cảnh báo (độ C)\"}},\"required\":[\"threshold\"]}",
    [](const String& args) {
      DynamicJsonDocument doc(256);
      if (deserializeJson(doc, args)) {
        return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Lỗi định dạng JSON\"}");
      }
      
      if(doc.containsKey("threshold")) {
        tempThreshold = doc["threshold"].as<float>();
        
        // CẬP NHẬT: Đồng bộ ngược con số này lên ứng dụng Blynk (Chân V4)
        Blynk.virtualWrite(V4, tempThreshold);
        hasSentTempAlert = false; // Reset cờ cảnh báo
        
        return WebSocketMCP::ToolResponse("{\"success\":true,\"message\":\"Đã cập nhật mức cảnh báo thành " + String(tempThreshold) + " độ C\"}");
      }
      return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Thiếu tham số threshold\"}");
    }
  );

  mcpClient.registerTool(
    "control_door",
    "Mở hoặc đóng cửa. Truyền state: open/close.",
    "{\"type\":\"object\",\"properties\":{\"state\":{\"type\":\"string\",\"enum\":[\"open\",\"close\"]}},\"required\":[\"state\"]}",
    [](const String& args) {
      DynamicJsonDocument doc(256);
      if (deserializeJson(doc, args)) {
        return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Lỗi định dạng JSON\"}");
      }
      
      String state = doc["state"];
      if (state == "open") {
        doorServo.write(DOOR_OPEN_ANGLE);   
        isDoorOpen = true;
        Blynk.virtualWrite(V2, 1);          
        return WebSocketMCP::ToolResponse("{\"success\":true,\"message\":\"Đã mở cửa\"}");
      } else if (state == "close") {
        doorServo.write(DOOR_CLOSE_ANGLE);  
        isDoorOpen = false;
        Blynk.virtualWrite(V2, 0);          
        return WebSocketMCP::ToolResponse("{\"success\":true,\"message\":\"Đã đóng cửa\"}");
      }
      return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Trạng thái không hợp lệ.\"}");
    }
  );

  mcpClient.registerTool(
    "control_fan",
     "Bật hoặc tắt quạt. Truyền state: on/off.",
    "{\"type\":\"object\",\"properties\":{\"state\":{\"type\":\"string\",\"enum\":[\"on\",\"off\"]}},\"required\":[\"state\"]}",
    [](const String& args) {
      DynamicJsonDocument doc(256);
      if (deserializeJson(doc, args)) {
        return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Lỗi định dạng JSON\"}");
      }
      
      String state = doc["state"];
      if (state == "on") {
        digitalWrite(FAN_PIN, RELAY_ON);        
        isFanOn = true;
        Blynk.virtualWrite(V3, 1);          
        return WebSocketMCP::ToolResponse("{\"success\":true,\"message\":\"Đã bật quạt\"}");
      } else if (state == "off") {
        digitalWrite(FAN_PIN, RELAY_OFF);         
        isFanOn = false;
        Blynk.virtualWrite(V3, 0);          
        return WebSocketMCP::ToolResponse("{\"success\":true,\"message\":\"Đã tắt quạt\"}");
      }
      return WebSocketMCP::ToolResponse("{\"success\":false,\"error\":\"Trạng thái không hợp lệ.\"}");
    }
  );
}

void onConnectionStatus(bool connected) {
  if (connected) {
    Serial.println("✅ MCP connected");
    registerMcpTools();
  }
}

// ========= WIFI EVENT =========
void WiFiEvent(WiFiEvent_t event) {
  switch(event) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      Serial.println("📡 WiFi connected");
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.print("✅ IP: ");
      Serial.println(WiFi.localIP());
      wifiLostTime = 0;
      Blynk.config(BLYNK_AUTH_TOKEN);
      Blynk.connect();
      if (!apMode && mcpEndpoint != "") {
        mcpClient.begin(mcpEndpoint.c_str(), onConnectionStatus);
      }
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      Serial.println("❌ WiFi mất kết nối");
      wifiLostTime = millis();
      WiFi.reconnect();
      break;
    default:
      break;
  }
}

// ========= WEB =========
void handleRoot() {
  preferences.begin("config", true);
  String ssid = preferences.getString("ssid", "");
  String pass = preferences.getString("pass", "");
  String mcp  = preferences.getString("mcp", "");
  String tools = preferences.getString("tools", "[]");
  preferences.end();
  
  int n = WiFi.scanNetworks();
  String wifiList = "";
  for (int i = 0; i < n; i++) {
    wifiList += "<li onclick=\"selectSSID('" + WiFi.SSID(i) + "')\">";
    wifiList += WiFi.SSID(i) + " (" + String(WiFi.RSSI(i)) + " dBm)";
    wifiList += "</li>";
  }
  
  String html = R"rawliteral(
    <!DOCTYPE html>
    <html>
    <head>
    <meta charset="UTF-8">
    <title>Cấu hình ESP32</title>
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <style>
    * { box-sizing: border-box; }
    body { margin: 0; font-family: Arial, sans-serif; background: #eef2f5; }
    .header { background: #2c3e50; color: white; padding: 15px; text-align: center; font-size: 18px; }
    .container { max-width: 600px; margin: 20px auto; padding: 15px; }
    .card { background: white; padding: 25px; border-radius: 14px; box-shadow: 0 6px 14px rgba(0,0,0,0.08); margin-bottom: 20px; }
    h2 { margin-top: 0; color: #2c3e50; }
    label { font-weight: bold; color: #34495e; display: block; margin-top: 12px; margin-bottom: 4px; }
    input, textarea { width: 100%; padding: 10px; border-radius: 8px; border: 1px solid #ccc; font-size: 14px; transition: 0.2s; box-sizing: border-box; }
    input:focus, textarea:focus { border-color: #3b82f6; outline: none; box-shadow: 0 0 5px rgba(59,130,246,0.3); }
    .password-row { display: flex; align-items: center; gap: 10px; margin-top: 5px; }
    .password-row input { flex: 1; min-width: 0; }
    .show-pass { display: flex; align-items: center; gap: 4px; font-size: 14px; color: #555; white-space: nowrap; }
    button { width: 100%; padding: 12px; background: #3b82f6; color: white; border: none; border-radius: 10px; font-size: 16px; cursor: pointer; margin-top: 15px; }
    button:hover { background: #2563eb; }
    .wifi-list { max-height: 180px; overflow-y: auto; }
    .wifi-item { padding: 10px; border-radius: 8px; margin-bottom: 5px; background: #f8fafc; cursor: pointer; transition: 0.2s; }
    .wifi-item:hover { background: #e0ecff; }
    .note { font-size: 13px; color: #666; margin-top: 5px; }
    </style>
    <script>
    function selectSSID(name){ document.getElementById("ssid").value = name; }
    function togglePassword() { var x = document.getElementById("pass"); x.type = (x.type === "password") ? "text" : "password"; }
    function refreshWifi(){ location.reload(); }
    </script>
    </head>
    <body>
    <div class="header">⚙️ ESP32 CONFIG</div>
    <div class="container">
    <div class="card">
    <h2>📡 Danh sách WiFi</h2>
    <div class="wifi-list">)rawliteral" + wifiList + R"rawliteral(</div>
    <button onclick="refreshWifi()">🔄 Quét lại WiFi</button>
    </div>
    <div class="card">
    <h2>🛠️ Cấu hình</h2>
    <form method="POST" action="/save">
    <label>SSID</label>
    <input id="ssid" name="ssid" value=")rawliteral" + ssid + R"rawliteral(">
    <label>Mật khẩu</label>
    <div class="password-row">
      <input type="password" id="pass" name="pass" value=")rawliteral" + pass + R"rawliteral(">
      <label class="show-pass">
        <input type="checkbox" onclick="togglePassword()"> Hiện
      </label>
    </div>
    <label>MCP Endpoint</label>
    <input name="mcp" value=")rawliteral" + mcp + R"rawliteral(">
    <label>Tools JSON</label>
    <div class="note">Thêm tool mới theo cú pháp: {"name":"fan_control","desc":"Quạt","pin":2},</div>
    <textarea name="tools" rows="8">)rawliteral" + tools + R"rawliteral(</textarea>
    <button type="submit">💾 Lưu cấu hình</button>
    </form>
    </div>
    </div>
    </body>
    </html>
  )rawliteral";
  
  server.send(200, "text/html; charset=utf-8", html);
}

void handleSave() {
  saveConfig(
    server.arg("ssid"),
    server.arg("pass"),
    server.arg("mcp"),
    server.arg("tools")
  );
  server.send(200, "text/html; charset=utf-8", "Đã lưu! Khởi động lại...");
  delay(1500);
  ESP.restart();
}

// ========= CONFIG MODE =========
void startConfigMode() {
  Serial.println("⚙️ CONFIG MODE");
  WiFi.disconnect(true);
  delay(500);
  WiFi.softAP("ESP32_Config", "12345678");
  Serial.println(WiFi.softAPIP());
  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.begin();
  apMode = true;
}

// ========= BUTTON =========
void handleButton() {
  if (digitalRead(BOOT_PIN) == LOW) {
    if (!buttonHolding) {
      buttonHolding = true;
      buttonPressStart = millis();
    }
    if (millis() - buttonPressStart > 5000 && !apMode) {
      startConfigMode();
    }
  } else {
    buttonHolding = false;
  }
}

// ========= SETUP =========
void setup() {
  Serial.begin(115200);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  
  dht.begin();
  pinMode(WARNING_LED_PIN, OUTPUT);
  digitalWrite(WARNING_LED_PIN, LOW);
  
  pinMode(FAN_PIN, OUTPUT);
  digitalWrite(FAN_PIN, RELAY_OFF); 
  
  ESP32PWM::allocateTimer(0);
  doorServo.setPeriodHertz(50); 
  doorServo.attach(SERVO_PIN, 500, 2400); 
  doorServo.write(DOOR_CLOSE_ANGLE); 
  
  loadConfig();
  WiFi.onEvent(WiFiEvent);
  
  if (wifi_ssid == "") {
    startConfigMode();
    return;
  }
  
  Serial.println("🚀 STA MODE");
  WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(500);
    Serial.print(".");
  }
  
  if (WiFi.status() != WL_CONNECTED) {
    startConfigMode();
    return;
  }
  Serial.println("\n✅ WiFi OK");
}

// ========= LOOP =========
void loop() {
  if (apMode) {
    server.handleClient();
  } else {
    if (WiFi.status() == WL_CONNECTED) {
      mcpClient.loop();
      Blynk.run(); 
    }
    
    if (wifiLostTime > 0 && millis() - wifiLostTime > 15000) {
      Serial.println("⚠️ WiFi mất lâu → AP mode");
      startConfigMode();
    }
    
    // Đọc DHT11 mỗi 2 giây
    if (millis() - lastDhtRead > 2000) {
      lastDhtRead = millis();
      float t = dht.readTemperature();
      
      if (!isnan(t)) {
        Blynk.virtualWrite(V0, t);
        
        // ---------------- XỬ LÝ ĐÈN LED CẢNH BÁO TỰ ĐỘNG ----------------
        if (t >= tempThreshold) {
          
          // 1. Bật đèn cảnh báo tại chỗ và đồng bộ V1 lên Blynk
          if (digitalRead(WARNING_LED_PIN) == LOW) { 
            digitalWrite(WARNING_LED_PIN, HIGH); 
            Blynk.virtualWrite(V1, 1);           
          }
          
          // 2. Gửi thông báo chủ động lên Chatbot Xiaozhi
          if (!hasSentTempAlert) {
            String msg = "Nhiệt độ môi trường đang là " + String(t) + " độ C, vượt quá mức " + String(tempThreshold) + " độ. Đề nghị bạn xử lý ngay!";
            String payload = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{\"message\":\"" + msg + "\"}}";
            
            mcpClient.sendMessage(payload); 
            Serial.println("🚨 Đã gửi cảnh báo lên Chatbot: " + msg);
            hasSentTempAlert = true; 
          }

        } else {
          // 1. Tắt đèn cảnh báo và đồng bộ V1 lên Blynk
          if (digitalRead(WARNING_LED_PIN) == HIGH) { 
            digitalWrite(WARNING_LED_PIN, LOW);  
            Blynk.virtualWrite(V1, 0);           
          }
          
          // 2. Reset cờ cảnh báo 
          if (hasSentTempAlert) {
            Serial.println("✅ Nhiệt độ đã trở lại bình thường.");
            hasSentTempAlert = false;
          }
        }
      }
    }
  }
  handleButton();
}