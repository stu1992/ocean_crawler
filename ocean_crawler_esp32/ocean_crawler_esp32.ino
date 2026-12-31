#include "secrets.h"
#include <NMEAGPS.h>

#include <WiFi.h>
#include <Arduino.h>
#include <NimBLEDevice.h>

#include <SPIMemory.h>
#include <ArduinoJson.h>

/*
High level schematics

using a mcp1700-3302e as a voltage regulator from 5V to 3.3v. It plugs in with the flat side facing you
left pin is ground
middle pin is 5v voltage in
right pin ins 3.3v out

I also have a voltage bridge from the battery to a voltage pin to get metrics on that

4.7v |   |-|-|   |-ground for esp32 and battery
     |   | | |   |
     \10K/ | \10K/
           |
          voltage pin

finally we have a mosfet switching the flash memory and gsp unit on and off when we need deep sleep on the 3.3v rail
with the plastic facing you
left pin is our triggering gpio to switch the load
middle pin is connecting to the ground rail which is on the 3.3v always on circuit but not actually connected to the esp32
right pin connects to the ground. which completes the circtuit for the 3.3v rail
there is a 10k resistor between the left and right pins. the connection feels sticky otherwise
*/

//------------------------------------------------------------
// Pins, Flash & RTC Ring-Buffer State
//------------------------------------------------------------
#include <GPSport.h>
static const int RXPin = 16, TXPin = 17;

#define SLEEP_SECONDS      10
#define WAKE_TIMEOUT_MS    15000

#define FLASH_CS           5
#define SLOT_SIZE          256
#define SECTOR_SIZE        4096
#define HALF_WAY_ADDRESS   1048576
#define TOTAL_SLOTS        (HALF_WAY_ADDRESS / SLOT_SIZE)
#define HALF_WAY           (HALF_WAY_ADDRESS / SLOT_SIZE)

SPIFlash flash(FLASH_CS);

// Readings ring buffer: [0, HALF_WAY)
RTC_DATA_ATTR uint32_t currentReadSlot = 0;
RTC_DATA_ATTR uint32_t targetReadSlot = 0;
RTC_DATA_ATTR uint32_t pendingReadCount = 0;

// Diagnostics ring buffer: [HALF_WAY, 2 * HALF_WAY)
RTC_DATA_ATTR uint32_t currentDiagnosticsSlot = HALF_WAY;
RTC_DATA_ATTR uint32_t targetDiagnosticsSlot = HALF_WAY;
RTC_DATA_ATTR uint32_t pendingDiagCount = 0;

const int WATCHDOG_RESET = 60;
// Keep small & repeatable so JSON stays well inside negotiated MTU without chunking
const int REST_PAYLOAD_SIZE = 1;
int watchdog = WATCHDOG_RESET;
bool foundSignal = false;
const unsigned long POWER_DOWN_PERIOD = 60*10;
const unsigned long DIAGNOSTIC_PERIOD = 60000;
const int GPS_POWER = 22;
const int VOLTAGE_PIN = 32;
const int DIAGNOSTICS_OVERRIDE = 15;


RTC_DATA_ATTR uint32_t systemFlags = 0;
#define GPS_FORCED     (1UL << 0)  // if the GPS module doesn't lock and doesn't increment watch dog. potential wiring fault
#define VOLTAGE_LOW     (1UL << 1)  // if the battery goes below 3.5v we will need to address the lifespan of the device

RTC_DATA_ATTR unsigned long lastDiagnosticMessage = 0;
RTC_DATA_ATTR unsigned long millisTracked = 0;
RTC_DATA_ATTR uint32_t lastLockTimestamp = 0;

RTC_DATA_ATTR unsigned int tries = 0;
char triesThisTime = 0;
RTC_DATA_ATTR unsigned int successfulLocks = 1; // make one just to force a diagnostics read
float averageTryCount = 0;

RTC_DATA_ATTR unsigned int attempts = 0;
RTC_DATA_ATTR unsigned int totalSatellites = 0;
float averageSatelliteCount = 0;

RTC_DATA_ATTR unsigned int wakeups = 0;
RTC_DATA_ATTR unsigned int locks = 1; // make one just to force a diagnostics read
float averageWakeupPerLock = 0;

//------------------------------------------------------------
// BLE Config & Synchronization
//------------------------------------------------------------
#define BLE_TIMEOUT_MS  10000
#define API_TIMEOUT_MS  12000

#define SERVICE_UUID "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define TX_CHAR_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a8"
#define STATUS_UUID  "1c95d5e3-d8f7-413a-bf3d-7a2e5d7be87e"

NimBLECharacteristic* pDataChar = nullptr;
NimBLECharacteristic* pStatusChar = nullptr;

volatile bool deviceConnected = false;
volatile bool clientSubscribed = false;
volatile bool indicateInFlight = false;
volatile bool indicateAcked = false;
volatile int  pythonStatus = -1;

class ServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) override {
        deviceConnected = true;
    }
    void onDisconnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo, int reason) override {
        deviceConnected = false;
        clientSubscribed = false;
        indicateInFlight = false;
        NimBLEDevice::startAdvertising();
    }
};

class DataCallbacks : public NimBLECharacteristicCallbacks {
    void onSubscribe(NimBLECharacteristic* pChar, NimBLEConnInfo& connInfo, uint16_t subValue) override {
        clientSubscribed = (subValue & 0x0002) != 0;
    }

    void onStatus(NimBLECharacteristic* pChar, NimBLEConnInfo& connInfo, int code) override {
        if (code == BLE_HS_EDONE) {
            indicateAcked = true;
        }
        indicateInFlight = false;
    }
};

class StatusCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* pChar, NimBLEConnInfo& connInfo) override {
        std::string val = pChar->getValue();
        if (!val.empty()) {
            pythonStatus = static_cast<uint8_t>(val[0]);
        }
    }
};

//------------------------------------------------------------
// NeoGPS Checks
//------------------------------------------------------------
#if !defined( NMEAGPS_PARSE_RMC )
  #error You must uncomment NMEAGPS_PARSE_RMC in NMEAGPS_cfg.h!
#endif
#if !defined( GPS_FIX_TIME )
  #error You must uncomment GPS_FIX_TIME in GPSfix_cfg.h!
#endif
#if !defined( GPS_FIX_LOCATION )
  #error You must uncomment GPS_FIX_LOCATION in GPSfix_cfg.h!
#endif
#if !defined( GPS_FIX_SPEED )
  #error You must uncomment GPS_FIX_SPEED in GPSfix_cfg.h!
#endif
#if !defined( GPS_FIX_SATELLITES )
  #error You must uncomment GPS_FIX_SATELLITES in GPSfix_cfg.h!
#endif
#ifdef NMEAGPS_INTERRUPT_PROCESSING
  #error You must *NOT* define NMEAGPS_INTERRUPT_PROCESSING in NMEAGPS_cfg.h!
#endif

static NMEAGPS gps;

//------------------------------------------------------------
// Flash Ring-Buffer Logging Helpers
//------------------------------------------------------------
bool logJsonRecordReading(uint32_t timestamp, String latitude, String longitude) {
  JsonDocument doc;
  doc["timestamp"] = timestamp;
  doc["latitude"] = serialized(latitude);
  doc["longitude"] = serialized(longitude);

  String jsonStr;
  serializeJson(doc, jsonStr);
  if (jsonStr.length() + 4 >= SLOT_SIZE) {
    Serial.println("Error: JSON string too large for SLOT_SIZE!");
    return false;
  }

  uint32_t targetAddr = currentReadSlot * SLOT_SIZE;
  if (targetAddr % SECTOR_SIZE == 0) {
    Serial.println("erasing sector");
    flash.eraseSector(targetAddr);
  }

  if (flash.writeStr(targetAddr, jsonStr)) {
    Serial.printf("Saved reading slot %lu (0x%06lX): %s\n", currentReadSlot, targetAddr, jsonStr.c_str());
    currentReadSlot = (currentReadSlot + 1) % HALF_WAY;
    if (pendingReadCount < HALF_WAY) {
      pendingReadCount++;
    } else {
      targetReadSlot = (targetReadSlot + 1) % HALF_WAY;
    }
    return true;
  }
  return false;
}

bool logJsonRecordDiagnostic(double avgTry, double avgSat, double avgWake, long uptimeMs, long lastLockTs, double voltage, uint32_t systemFlags) {
  JsonDocument doc;
  doc["avgTry"] = avgTry;
  doc["avgSat"] = avgSat;
  doc["avgWake"] = avgWake;
  doc["uptime"] = uptimeMs;
  doc["lastLockTs"] = lastLockTs;
  doc["voltage"] = voltage;
  doc["flags"] = systemFlags;

  String jsonStr;
  serializeJson(doc, jsonStr);
  if (jsonStr.length() + 4 >= SLOT_SIZE) {
    Serial.println("Error: Diagnostic JSON too large for SLOT_SIZE!");
    return false;
  }

  uint32_t targetAddr = currentDiagnosticsSlot * SLOT_SIZE;
  if (targetAddr % SECTOR_SIZE == 0) {
    Serial.println("erasing sector");
    flash.eraseSector(targetAddr);
  }

  if (flash.writeStr(targetAddr, jsonStr)) {
    Serial.printf("Saved diag slot %lu (0x%06lX): %s\n", currentDiagnosticsSlot, targetAddr, jsonStr.c_str());
    uint32_t offset = (currentDiagnosticsSlot - HALF_WAY + 1) % HALF_WAY;
    currentDiagnosticsSlot = HALF_WAY + offset;
    if (pendingDiagCount < HALF_WAY) {
      pendingDiagCount++;
    } else {
      uint32_t readOffset = (targetDiagnosticsSlot - HALF_WAY + 1) % HALF_WAY;
      targetDiagnosticsSlot = HALF_WAY + readOffset;
    }
    return true;
  }
  return false;
}

static String stringL(int32_t degE7) {
  String result = "";
  if (degE7 < 0) { degE7 = -degE7; result += '-'; }
  int32_t deg = degE7 / 10000000L;
  result += deg; result += '.';
  degE7 -= deg * 10000000L;
  int32_t factor = 1000000L;
  while ((degE7 < factor) && (factor > 1L)) { result += '0'; factor /= 10L; }
  result += degE7;
  return result;
}

//------------------------------------------------------------
// Paginated BLE Indication + ACK Helper
//------------------------------------------------------------
bool sendPageAndWaitAck(const String& payload) {
  if (!deviceConnected || !clientSubscribed || pDataChar == nullptr) {
    return false;
  }

  indicateAcked = false;
  indicateInFlight = true;
  pythonStatus = -1;

  pDataChar->setValue(reinterpret_cast<const uint8_t*>(payload.c_str()), payload.length());
  if (!pDataChar->indicate()) {
    indicateInFlight = false;
    Serial.println("indicate() failed to queue");
    return false;
  }
  Serial.println("Sent page: " + payload);

  unsigned long ackStart = millis();
  while (indicateInFlight && (millis() - ackStart < BLE_TIMEOUT_MS)) {
    delay(20);
  }
  if (!indicateAcked) {
    Serial.println("Timed out waiting for BLE indication ACK");
    return false;
  }

  unsigned long statusStart = millis();
  while (pythonStatus == -1 && (millis() - statusStart < API_TIMEOUT_MS)) {
    delay(20);
  }
  if (pythonStatus != 1) {
    Serial.printf("Python rejected or timed out (status=%d)\n", pythonStatus);
    return false;
  }

  return true;
}

bool sendPendingPages(
    const char* keyName,
    uint32_t baseSlot,
    uint32_t& cursorSlot,
    uint32_t& pendingCount
) {
  while (pendingCount > 0) {
    int count = 0;
    uint32_t nextSlot = cursorSlot;
    uint32_t toTake = (pendingCount < static_cast<uint32_t>(REST_PAYLOAD_SIZE))
                          ? pendingCount
                          : static_cast<uint32_t>(REST_PAYLOAD_SIZE);

    String body = "{\"uuid\":\"" + String(UUID) + "\",\"" + String(keyName) + "\":[";

    while (count < static_cast<int>(toTake)) {
      String flashRead = "";
      uint32_t addr = nextSlot * SLOT_SIZE;
      if (!flash.readStr(addr, flashRead)) {
        break;
      }
      if (count > 0) {
        body += ",";
      }
      body += flashRead;

      uint32_t rel = (nextSlot - baseSlot + 1) % HALF_WAY;
      nextSlot = baseSlot + rel;
      count++;
    }
    body += "]}";

    if (count == 0) {
      break;
    }

    if (!sendPageAndWaitAck(body)) {
      return false;
    }

    cursorSlot = nextSlot;
    pendingCount -= static_cast<uint32_t>(count);
  }
  return true;
}

void clearReadingsBuffer() {
  WiFi.mode(WIFI_OFF);
  NimBLEDevice::init("ESP32_Sender");
  NimBLEDevice::setMTU(256);

  NimBLEServer* pServer = NimBLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  NimBLEService* pService = pServer->createService(SERVICE_UUID);
  pDataChar = pService->createCharacteristic(
      TX_CHAR_UUID,
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::INDICATE
  );
  pDataChar->setCallbacks(new DataCallbacks());

  pStatusChar = pService->createCharacteristic(
      STATUS_UUID,
      NIMBLE_PROPERTY::WRITE
  );
  pStatusChar->setCallbacks(new StatusCallbacks());

  pService->start();
  NimBLEDevice::getAdvertising()->addServiceUUID(SERVICE_UUID);
  NimBLEDevice::startAdvertising();

  unsigned long startMs = millis();
  while ((!deviceConnected || !clientSubscribed) && (millis() - startMs < BLE_TIMEOUT_MS)) {
    delay(100);
  }

  if (!deviceConnected || !clientSubscribed) {
    Serial.println("BLE client did not connect/subscribe in time.");
    return;
  }

  bool ok = sendPendingPages("readings", 0, targetReadSlot, pendingReadCount);
  if (ok) {
    ok = sendPendingPages("diagnostics", HALF_WAY, targetDiagnosticsSlot, pendingDiagCount);
  }
  Serial.printf("Transfer complete, ok=%d (pending reads=%lu, diags=%lu)\n",
                ok ? 1 : 0, pendingReadCount, pendingDiagCount);
}

void ocean_crawler_diagnostics() {
  averageTryCount = static_cast<float>(tries) / static_cast<float>(successfulLocks);
  averageSatelliteCount = static_cast<float>(totalSatellites) / static_cast<float>(attempts ? attempts : 1);
  averageWakeupPerLock = static_cast<float>(wakeups) / static_cast<float>(locks);

  double voltage = (static_cast<double>(analogRead(VOLTAGE_PIN)) * 2.0) / 1000.0;

    Serial.print("UPDATE: {\"diagnostics\" : {");
    Serial.print("\"averageTryCount\" : ");
    Serial.print(averageTryCount);
    Serial.print(", \"averageSatelliteCount\" : ");
    Serial.print(averageSatelliteCount);
    Serial.print(", \"averageWakeupPerLock\" : ");
    Serial.print(averageWakeupPerLock);
    Serial.print(", \"uptime\" : ");
    Serial.print(millisTracked);
    Serial.print(", \"lastLockTimestamp\" : ");
    Serial.print(lastLockTimestamp);
    Serial.print(", \"voltage\" : ");
    Serial.print(double((analogRead(VOLTAGE_PIN)* 2))/1000);
    Serial.println("}}");
  logJsonRecordDiagnostic(
      averageTryCount,
      averageSatelliteCount,
      averageWakeupPerLock,
      static_cast<long>(millisTracked),
      static_cast<long>(lastLockTimestamp),
      voltage,
      systemFlags
  );
  // clearing flags after write
  systemFlags &= ~VOLTAGE_LOW;
  systemFlags &= ~GPS_FORCED;
}

static void doSomeWork(const gps_fix &fix) {
  if (fix.valid.location && fix.satellites >= 6) {
    foundSignal = true;
    systemFlags &= ~GPS_FORCED;
    watchdog = WATCHDOG_RESET;
    uint32_t timestamp = static_cast<NeoGPS::clock_t>(fix.dateTime) + 946684800UL;

    Serial.println("");
    Serial.print("UPDATE: {\"readings\" : [{\"timestamp\" : ");
    Serial.print(timestamp);
    Serial.print(", \"latitude\" : ");
    Serial.print(stringL(fix.latitudeL()));
    Serial.print(", \"longitude\" : ");
    Serial.print(stringL(fix.longitudeL()));
    Serial.println("}]}");
    
    logJsonRecordReading(timestamp, stringL(fix.latitudeL()), stringL(fix.longitudeL()));

    lastLockTimestamp = timestamp;
    successfulLocks++;
    locks++;
    tries += triesThisTime;
    triesThisTime = 0;
  } else {
    Serial.print(", ");
    Serial.print(fix.satellites);
  }
  totalSatellites += fix.satellites;
}

void setup() {
  WiFi.mode(WIFI_OFF);
  pinMode(GPS_POWER, OUTPUT);
  digitalWrite(GPS_POWER, HIGH);
  pinMode(VOLTAGE_PIN, INPUT);
  randomSeed(analogRead(A0));
  pinMode(DIAGNOSTICS_OVERRIDE, INPUT);

  DEBUG_PORT.begin(115200);
  while (!DEBUG_PORT) {}

  while (!flash.begin()) {
    Serial.println("Flash init failed!");
    delay(500);
    flash.powerUp();
  }

  Serial.println("Flash init SUCCESS"); 
  Serial.print("Server is ");
  Serial.print(currentReadSlot - targetReadSlot);
  Serial.println(" reads behind.");
  Serial.print("Server is ");
  Serial.print(currentDiagnosticsSlot - targetDiagnosticsSlot);
  Serial.println(" diagnostic entries behind.");
  Serial.print("Will update in ");
  Serial.print(double((lastDiagnosticMessage + DIAGNOSTIC_PERIOD) - millisTracked)/1000 );
  Serial.println(" waking seconds.");
  Serial.print("Battery voltage: "); 
  Serial.print(double((analogRead(VOLTAGE_PIN)* 2))/1000);
  Serial.println("V.");
  if((double((analogRead(VOLTAGE_PIN)* 2))/1000) < 3.5){
    systemFlags |= (VOLTAGE_LOW);
  }

  Serial2.begin(9600, SERIAL_8N1, RXPin, TXPin);
  wakeups++;
}

void sleep(){
  Serial.println("Forced sleeping");
  flash.powerDown();
  DEBUG_PORT.flush();
  DEBUG_PORT.end();
  gpsPort.flush();
  digitalWrite(GPS_POWER, LOW);

  NimBLEDevice::deinit(true);
  esp_sleep_enable_timer_wakeup(POWER_DOWN_PERIOD * 1000000ULL);
  esp_deep_sleep_start();
}
void loop() {
  if(millis() > (static_cast<unsigned long>(WATCHDOG_RESET) * 2000UL)){
    systemFlags |= (GPS_FORCED);
    ocean_crawler_diagnostics();
    sleep();
  }
  while (gps.available(gpsPort)) {
    while (!foundSignal && gps.available(gpsPort)) {
      triesThisTime++;
      attempts++;
      doSomeWork(gps.read());
    }

    if (foundSignal || watchdog <= 0 || millis() > (static_cast<unsigned long>(WATCHDOG_RESET) * 1000UL)) {
      DEBUG_PORT.println("\n");
      millisTracked += millis();
      if (!foundSignal && random(1) == 0) {
        //logJsonRecordReading(100, "-38.141654", "145.1510192"); // only for diagnostics
      }

      if ((millisTracked > lastDiagnosticMessage + DIAGNOSTIC_PERIOD && successfulLocks > 0 && locks > 0 || systemFlags != 0)
          || digitalRead(DIAGNOSTICS_OVERRIDE) == HIGH) {
        ocean_crawler_diagnostics();
        lastDiagnosticMessage = millisTracked;
        clearReadingsBuffer();
      }
      Serial.println("sleeping");
      flash.powerDown();
      DEBUG_PORT.flush();
      DEBUG_PORT.end();
      gpsPort.flush();
      digitalWrite(GPS_POWER, LOW);

      NimBLEDevice::deinit(true);
      esp_sleep_enable_timer_wakeup(POWER_DOWN_PERIOD * 1000000ULL);
      esp_deep_sleep_start();
    } else {
      watchdog--;
    }
    foundSignal = false;
  }
}