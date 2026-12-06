#include <ESP8266WiFi.h>
#include <ArduinoOTA.h>

//////////////////////////
// CONFIGURATION
//////////////////////////

const char *ssid = "YOUR_WIFI_SSID";
const char *password = "YOUR_WIFI_PASSWORD";
const char *otaPassword = "supersecret123"; // OTA upload password
const char *otaHostname = "wemos-r2-01";    // Unique hostname for mDNS

//////////////////////////
// GLOBALS
//////////////////////////

unsigned long previousWifiCheck = 0;
const unsigned long wifiCheckInterval = 10000; // Check Wi-Fi every 10s

//////////////////////////
// SETUP
//////////////////////////
void setup()
{
    Serial.begin(115200);
    Serial.println();
    Serial.println("Booting Wemos R2 OTA...");

    connectWiFi();

    setupOTA();

    Serial.println("Setup complete. Waiting for OTA updates...");
}

//////////////////////////
// LOOP
//////////////////////////
void loop()
{
    ArduinoOTA.handle();

    // Periodically check Wi-Fi connection
    if (millis() - previousWifiCheck > wifiCheckInterval)
    {
        previousWifiCheck = millis();
        if (WiFi.status() != WL_CONNECTED)
        {
            Serial.println("Wi-Fi lost. Reconnecting...");
            connectWiFi();
        }
    }
}

//////////////////////////
// WIFI CONNECT FUNCTION
//////////////////////////
void connectWiFi()
{
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, password);

    Serial.print("Connecting to Wi-Fi");
    int retries = 0;
    while (WiFi.waitForConnectResult() != WL_CONNECTED)
    {
        Serial.print(".");
        retries++;
        delay(3000);
        if (retries > 10)
        { // reset if cannot connect after ~30s
            Serial.println("\nFailed to connect. Restarting...");
            ESP.restart();
        }
    }

    Serial.println();
    Serial.print("Connected to Wi-Fi. IP: ");
    Serial.println(WiFi.localIP());
}

//////////////////////////
// OTA SETUP FUNCTION
//////////////////////////
void setupOTA()
{
    // Set hostname and password
    ArduinoOTA.setHostname(otaHostname);
    ArduinoOTA.setPassword(otaPassword);

    // Optional: handle OTA events
    ArduinoOTA.onStart([]()
                       { Serial.println("OTA Start"); });
    ArduinoOTA.onEnd([]()
                     { Serial.println("\nOTA End"); });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total)
                          { Serial.printf("OTA Progress: %u%%\r", (progress / (total / 100))); });
    ArduinoOTA.onError([](ota_error_t error)
                       {
    Serial.printf("OTA Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
    else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
    else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
    else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
    else if (error == OTA_END_ERROR) Serial.println("End Failed"); });

    ArduinoOTA.begin();
    Serial.println("OTA Ready. Hostname: " + String(otaHostname) + ".local");
}
//////////////////////////
// END
//////////////////////////