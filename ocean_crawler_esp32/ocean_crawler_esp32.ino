#include "secrets.h"
#include <NMEAGPS.h>

// wifi library
#include <WiFi.h>
//#include <WiFiMulti.h>

#include <HTTPClient.h>
HTTPClient http;

#include <SPIMemory.h>
#include <ArduinoJson.h>


//======================================================================
//  Program: NMEAloc.ino
//
//  Description:  This program only parses an RMC sentence for the lat/lon.
//
//  Prerequisites:
//     1) NMEA.ino works with your device (correct TX/RX pins and baud rate)
//     2) The RMC sentence has been enabled.
//     3) Your device sends an RMC sentence (e.g., $GPRMC).
//
//  'Serial' is for debug output to the Serial Monitor window.
//
//  License:
//    Copyright (C) 2014-2017, SlashDevin
//
//    This file is part of NeoGPS
//
//    NeoGPS is free software: you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation, either version 3 of the License, or
//    (at your option) any later version.
//
//    NeoGPS is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with NeoGPS.  If not, see <http://www.gnu.org/licenses/>.
//
//======================================================================


/*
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

// pull out serial pins for upload
// tx UNO pin 1 goes to rx gps pin
// rx UNO pin 0 goes to tx gps pin
// 9600 baud rate for serial
#include <GPSport.h>
static const int RXPin = 16, TXPin = 17;

#define FLASH_CS   5
#define SLOT_SIZE  256          // Max bytes per JSON string (must divide evenly into 4096)
#define SECTOR_SIZE 4096        // FL128LAVF1 sector erase size
#define TOTAL_SLOTS (8388608UL / SLOT_SIZE) // 65,536 slots on 16 MB chip. was 16777216UL but we want to partition the chip half for reads and half for diagnostics
#define HALF_WAY (16777216UL / SLOT_SIZE) 
SPIFlash flash(FLASH_CS);
RTC_DATA_ATTR uint32_t currentReadSlot = 0;
RTC_DATA_ATTR uint32_t targetReadAddr = 0;

RTC_DATA_ATTR uint32_t currentDiagnosticsSlot = 8388608UL; // make this a constant
RTC_DATA_ATTR uint32_t targetDiagnosticsReadAddr = 8388608UL;

// system globals
const int WATCHDOG_RESET = 60;
const int WATCHDOG_WIFI = 10;
const int REST_PAYLOAD_SIZE = 10;
int watchdog = WATCHDOG_RESET;
bool foundSignal = false;
const unsigned long POWER_DOWN_PERIOD = 60; // seconds
const unsigned long DIAGNOSTIC_PERIOD = 60000; // milliseconds
const int GPS_POWER = 22;
const int VOLTAGE_PIN = 32;
const int DIAGNOSTICS_OVERRIDE = 15;

RTC_DATA_ATTR unsigned long lastDiagnosticMessage = 0;
RTC_DATA_ATTR unsigned long millisTracked = 0;
RTC_DATA_ATTR unsigned long wokeUp = 0;

// diagnostics 

RTC_DATA_ATTR  uint32_t lastLockTimestamp = 0; // if we buffer diagnostics
// retries
RTC_DATA_ATTR  unsigned int tries = 0;
char triesThisTime = 0; // we only want to count tries for a successful lock
RTC_DATA_ATTR unsigned int successfulLocks = 1; // pretend we're getting stats
float averageTryCount = 0;

// satelites
RTC_DATA_ATTR unsigned int attempts = 0;
RTC_DATA_ATTR unsigned int totalSatellites = 0;
float averageSatelliteCount = 0;

// wakups
RTC_DATA_ATTR unsigned int wakeups = 0;
RTC_DATA_ATTR unsigned int locks = 1; // pretend we're getting stats
float averageWakeupPerLock = 0;


//------------------------------------------------------------
// Check that the config files are set up properly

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

//------------------------------------------------------------

static NMEAGPS  gps; // This parses the GPS characters

//----------------------------------------------------------------
//  Print the 32-bit integer degrees *as if* they were high-precision floats

// Helper: Find the first empty slot on boot so we don't overwrite existing logs
uint32_t findNextReadEmptySlot() {
  for (uint32_t i = 0; i < TOTAL_SLOTS; i++) {
    uint32_t addr = i * SLOT_SIZE;
    // Erased NOR flash bytes always read as 0xFF
    if (flash.readByte(addr) == 0xFF) {
      return i;
    }
  }
  return 0; // Chip is full, wrap around to 0
}
uint32_t findNextDiagnosticEmptySlot() {
  for (uint32_t i = 8388608UL; i < 8388608UL + TOTAL_SLOTS; i++) {
    uint32_t addr = i * SLOT_SIZE;
    // Erased NOR flash bytes always read as 0xFF
    if (flash.readByte(addr) == 0xFF) {
      return i;
    }
  }
  return 0; // Chip is full, wrap around to 0
}

// Write a JSON string to the next available slot
bool logJsonRecordReading(long timestamp, String latitude, String longitude) {
  // 1. Build the JSON string using ArduinoJson
  JsonDocument doc;
  doc["timestamp"] = timestamp;
  doc["latitude"] = serialized(latitude);
  doc["longitude"] = serialized(longitude);
  //Serial.println(doc);

  String jsonStr;
  serializeJson(doc, jsonStr);

  // Safety check: ensure string + 2-byte length header fits in SLOT_SIZE
  if (jsonStr.length() + 4 >= SLOT_SIZE) {
    Serial.println("Error: JSON string too large for SLOT_SIZE!");
    return false;
  }

  uint32_t targetAddr = currentReadSlot * SLOT_SIZE;

  // 2. If we are at the start of a 4KB sector, erase it before writing
  if (targetAddr % SECTOR_SIZE == 0) {
    flash.eraseSector(targetAddr);
  }

  // 3. Write the JSON string to flash
  if (flash.writeStr(targetAddr, jsonStr)) {
    Serial.printf("Saved to slot %lu (0x%06lX): %s\n", currentReadSlot, targetAddr, jsonStr.c_str());
    currentReadSlot = (currentReadSlot + 1) % TOTAL_SLOTS; // Advance and wrap around if full
    return true;
  }

  return false;
}


// Write a JSON string to the next available slot
bool logJsonRecordDiagnostic(double averageTryCount, double averageSatelliteCount, double averageWakeupPerLock, long millisTracked, long lastLockTimestamp, double voltage) {
  Serial.println("writing diagnotics");
  // 1. Build the JSON string using ArduinoJson
  JsonDocument doc;
  doc["averageTryCount"] = averageTryCount;
  doc["averageSatelliteCount"] = averageSatelliteCount;
  doc["averageWakeupPerLock"] = averageWakeupPerLock;
  doc["uptime"] = millisTracked;
  doc["lastLockTimestamp"] = lastLockTimestamp;
  doc["voltage"] = voltage;


  String jsonStr;
  serializeJson(doc, jsonStr);

  // Safety check: ensure string + 2-byte length header fits in SLOT_SIZE
  if (jsonStr.length() + 4 >= SLOT_SIZE) {
    Serial.println("Error: JSON string too large for SLOT_SIZE!");
    return false;
  }

  uint32_t targetAddr = currentDiagnosticsSlot * SLOT_SIZE;

  // 2. If we are at the start of a 4KB sector, erase it before writing
  if (targetAddr % SECTOR_SIZE == 0) {
    flash.eraseSector(targetAddr);
  }

  // 3. Write the JSON string to flash
  if (flash.writeStr(targetAddr, jsonStr)) {
    Serial.printf("Saved to slot %lu (0x%06lX): %s\n", currentDiagnosticsSlot, targetAddr, jsonStr.c_str());
    currentDiagnosticsSlot = ((currentDiagnosticsSlot + 1) % HALF_WAY); // Advance and wrap around if full
    Serial.print("diagnostics offset now ");
    Serial.println(currentDiagnosticsSlot);
    currentDiagnosticsSlot += 8388608UL; // move the offset up 
    Serial.print("diagnostics slot now ");
    Serial.println(currentDiagnosticsSlot);
    return true;
  }

  return false;
}


static void printL( Print & outs, int32_t degE7 );
static void printL( Print & outs, int32_t degE7 )
{
  // Extract and print negative sign
  if (degE7 < 0) {
    degE7 = -degE7;
    outs.print( '-' );
  }

  // Whole degrees
  int32_t deg = degE7 / 10000000L;
  outs.print( deg );
  outs.print( '.' );

  // Get fractional degrees
  degE7 -= deg*10000000L;

  // Print leading zeroes, if needed
  int32_t factor = 1000000L;
  while ((degE7 < factor) && (factor > 1L)){
    outs.print( '0' );
    factor /= 10L;
  }
  
  // Print fractional degrees
  outs.print( degE7 );
}

static String stringL( int32_t degE7 );
static String stringL( int32_t degE7 )
{
  String result = "";
  // Extract and print negative sign
  if (degE7 < 0) {
    degE7 = -degE7;
    result += ( '-' );
  }

  // Whole degrees
  int32_t deg = degE7 / 10000000L;
  result += ( deg );
  result += ( '.' );

  // Get fractional degrees
  degE7 -= deg*10000000L;

  // Print leading zeroes, if needed
  int32_t factor = 1000000L;
  while ((degE7 < factor) && (factor > 1L)){
    result += ( '0' );
    factor /= 10L;
  }
  
  // Print fractional degrees
  result += ( degE7 );
  return result;
}

void clearReadingsBuffer(){

  // fire up wifi conneciton
  int connectionAttempt = 0;
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_MINUS_1dBm);
  //WiFi.setTxPower(WIFI_POWER_11dBm); 
  WiFi.begin(SSID, WIFI_PASS);
  Serial.println("Connecting");
  while (WiFi.status() != WL_CONNECTED && connectionAttempt < WATCHDOG_WIFI) {
    delay(1000);
    connectionAttempt ++;
    Serial.print(".");
  }


  // try and connect
  bool everythingWorked = true; // blunt tool to not remove unpersisted events.
  if ((WiFi.status() == WL_CONNECTED)) {
    HTTPClient http;
    WiFiClient client;
    Serial.println("Connected");
    delay(2000);
    

  //Serial.println("\n--- Dumping Stored JSON Logs ---");
    Serial.print("\ncurent slot is ");
    Serial.println(currentReadSlot);
    Serial.print("next read address is ");
    Serial.println(targetReadAddr);
    uint32_t i = targetReadAddr;
  while ( i < currentReadSlot && everythingWorked) {
    Serial.print("\ncurent slot is ");
    Serial.println(currentReadSlot);
    Serial.print("next read address is ");
    Serial.println(targetReadAddr);
      int payloadCount = 0;
      bool hasMultipleElements = false;
      http.begin(client, "http://192.168.0.150/api/addHistory");
      http.addHeader("content-type", "application/json");
      String httpRequestDataReadings = "{\"uuid\":\""+String(UUID)+"\", \"readings\":[";
      while(i < currentReadSlot && payloadCount < REST_PAYLOAD_SIZE){
      Serial.println("\nadding a read to the payload ");
      uint32_t addr = i * SLOT_SIZE;

      String flashRead ="";
      if (flash.readStr(addr, flashRead)) {
        Serial.print("found: [");
        Serial.print(flashRead);
        Serial.print("]\n");
      if(hasMultipleElements){
      httpRequestDataReadings +=","; // technically not correct JSON if we have a leading or trailing comma
      }
      httpRequestDataReadings += flashRead;
      
      hasMultipleElements = true;
      }else{
        Serial.print("done\n");
        break;
      }
      i++;
      payloadCount++;
    }
    httpRequestDataReadings+= "]}";
      Serial.println("--------------------------------\n");
    int httpResponseCodeReadings = http.POST(httpRequestDataReadings);
    Serial.println(httpRequestDataReadings);
    Serial.println(httpResponseCodeReadings);
    if(httpResponseCodeReadings != 200){
      everythingWorked = false;
      Serial.println("\nfailed with " + httpResponseCodeReadings);
    }else{
      targetReadAddr = i; // take our current seek point to where the iteration is
      Serial.println("\nsuccess");
    }
    http.end();
    delay(50);
    }

  // diagnostics
  
  //Serial.println("\n--- Dumping Stored JSON Logs ---");
    Serial.print("\ncurent slot is ");
    Serial.println(currentDiagnosticsSlot);
    Serial.print("next read address is ");
    Serial.println(currentDiagnosticsSlot);
    i = targetDiagnosticsReadAddr;
  while ( i < currentDiagnosticsSlot && everythingWorked) {
    Serial.print("\ncurent slot is ");
    Serial.println(currentDiagnosticsSlot);
    Serial.print("next read address is ");
    Serial.println(targetDiagnosticsReadAddr);

      int payloadCount = 0;
      bool hasMultipleElements = false;
      http.begin(client, "http://192.168.0.150/api/addDiagnostics");
      http.addHeader("content-type", "application/json");
      String httpRequestDataReadings = "{\"uuid\":\""+String(UUID)+"\", \"diagnostics\":[";
      while(i < currentDiagnosticsSlot && payloadCount < REST_PAYLOAD_SIZE){
      Serial.println("\nadding a diagnostic to the payload ");
      uint32_t addr = i * SLOT_SIZE;

      String flashRead ="";
      if (flash.readStr(addr, flashRead)) {
        Serial.print("found: [");
        Serial.print(flashRead);
        Serial.print("]\n");
      if(hasMultipleElements){
      httpRequestDataReadings +=","; // technically not correct JSON if we have a leading or trailing comma
      }
      httpRequestDataReadings += flashRead;
      
      hasMultipleElements = true;
      }else{
        Serial.print("done\n");
        break;
      }
      i++;
      payloadCount++;
    }
    httpRequestDataReadings+= "]}";
      Serial.println("--------------------------------\n");
    int httpResponseCodeReadings = http.POST(httpRequestDataReadings);
    Serial.println(httpRequestDataReadings);
    Serial.println(httpResponseCodeReadings);
    if(httpResponseCodeReadings != 200){
      everythingWorked = false;
      Serial.println("\nfailed with " + httpResponseCodeReadings);
    }else{
      targetDiagnosticsReadAddr = i; // take our current seek point to where the iteration is
      Serial.println("\nsuccess");
    }
    http.end();
    delay(50);
    }
  }

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}


void ocean_crawler_diagnostics()
{
  averageTryCount =  (float)tries / (float)successfulLocks;
  averageSatelliteCount = (float)totalSatellites / (float)attempts;
  averageWakeupPerLock = (float)wakeups / (float)locks;
    DEBUG_PORT.print("UPDATE: {\"diagnostics\" : {");
    DEBUG_PORT.print("\"averageTryCount\" : ");
    DEBUG_PORT.print(averageTryCount);
    DEBUG_PORT.print(", \"averageSatelliteCount\" : ");
    DEBUG_PORT.print(averageSatelliteCount);
    DEBUG_PORT.print(", \"averageWakeupPerLock\" : ");
    DEBUG_PORT.print(averageWakeupPerLock);
    DEBUG_PORT.print(", \"uptime\" : ");
    DEBUG_PORT.print(millisTracked);
    DEBUG_PORT.print(", \"lastLockTimestamp\" : ");
    DEBUG_PORT.print(lastLockTimestamp);
    DEBUG_PORT.print(", \"voltage\" : ");
    DEBUG_PORT.print(double((analogRead(VOLTAGE_PIN)* 2))/1000);
    DEBUG_PORT.println("}}");
    logJsonRecordDiagnostic(averageTryCount, averageSatelliteCount, averageWakeupPerLock, millisTracked, lastLockTimestamp, double((analogRead(VOLTAGE_PIN)* 2))/1000);
    DEBUG_PORT.println("updated");
}


static void doSomeWork( const gps_fix & fix );
static void doSomeWork( const gps_fix & fix )
{
  //  This is the best place to do your time-consuming work, right after
  //     the RMC sentence was received.  If you do anything in "loop()",
  //     you could cause GPS characters to be lost, and you will not
  //     get a good lat/lon.
  //  For this example, we just print the lat/lon.  If you print too much,
  //     this routine will not get back to "loop()" in time to process
  //     the next set of GPS data.
  if (fix.valid.location && fix.satellites >= 6) {
    foundSignal = true;
    watchdog = WATCHDOG_RESET;
    
    // // create payload for post
    uint32_t timestamp = (NeoGPS::clock_t) fix.dateTime + 946684800UL;
    
    DEBUG_PORT.println("");
    DEBUG_PORT.print("UPDATE: {\"readings\" : [{\"timestamp\" : ");
    DEBUG_PORT.print(timestamp);
    DEBUG_PORT.print(", \"latitude\" : ");
    printL( DEBUG_PORT, fix.latitudeL() );
    DEBUG_PORT.print(", \"longitude\" : ");
    printL( DEBUG_PORT, fix.longitudeL() );
    DEBUG_PORT.println("}]}");


    // I just stuck at constructing strings for our memory requirements
    char buffer[11]; // Max uint32_t is 4294967295 (10 digits + 1 null terminator)
    char longBuf[24];
    char latBuf[24];
    snprintf(buffer, sizeof(buffer), "%lu", (unsigned long)timestamp);
    logJsonRecordReading(timestamp, stringL(fix.latitudeL()), stringL(fix.longitudeL()));

    lastLockTimestamp = timestamp; // diagnostics
    successfulLocks++; //diagnostics
    locks++; //diagnostics
    tries += triesThisTime;
    triesThisTime = 0;
  } else {
    // No valid location data yet!
    DEBUG_PORT.print(fix.satellites);
   DEBUG_PORT.println( " satellites" );
    // not required for benchmarking
  }
  totalSatellites += fix.satellites; // diagnostics

} // doSomeWork

//------------------------------------

static void GPSloop();
static void GPSloop()
{
  while (gps.available( Serial2 )){
   
    doSomeWork( gps.read() );
  }
    
} // GPSloop
  
//--------------------------

void setup()
{
  pinMode(GPS_POWER, OUTPUT);
  digitalWrite(GPS_POWER, HIGH);
  pinMode(VOLTAGE_PIN, INPUT);
  
  pinMode(DIAGNOSTICS_OVERRIDE, INPUT);
  DEBUG_PORT.begin(115200);
  while (!DEBUG_PORT)
    ;

  DEBUG_PORT.print( F("NMEAloc.INO: started\n") );
  DEBUG_PORT.print( F("fix object size = ") );
  DEBUG_PORT.println( sizeof(gps.fix()) );
  DEBUG_PORT.print( F("NMEAGPS object size = ") );
  DEBUG_PORT.println( sizeof(gps) );
  DEBUG_PORT.println( F("Looking for GPS device on " GPS_PORT_NAME) );


  #ifdef NMEAGPS_NO_MERGING
    DEBUG_PORT.println( F("Only displaying data from xxRMC sentences.\n  Other sentences may be parsed, but their data will not be displayed.") );
  #endif
  DEBUG_PORT.flush();
    while (!flash.begin()) {
   
    Serial.println("Flash init failed!");
    delay(500);
    flash.powerUp();
  }
  //flash.powerUp();
  Serial.println("Flash init SUCCESS"); 
  Serial.print("Current reads write location: ");
  Serial.println(currentReadSlot);
  Serial.print("Current reads read location: "); 
  Serial.println(targetReadAddr);
    Serial.print("Current diagnostics write location: ");
  Serial.println(currentDiagnosticsSlot);
  Serial.print("Current diagnostics read location: "); 
  Serial.println(targetDiagnosticsReadAddr);
  Serial.print("Battery voltage: "); 
  Serial.println(double((analogRead(VOLTAGE_PIN)* 2))/1000);
  Serial2.begin(9600, SERIAL_8N1, RXPin, TXPin); 
  wakeups++; //diagnostics
}

//--------------------------

void loop()
{
   while (gps.available( gpsPort )){
      while(foundSignal == false && gps.available( gpsPort )){
        triesThisTime++; //diagnostics
        attempts++; //diagnostics
        //Serial.println(analogRead(VOLTAGE_PIN)* 0.0017341286749);
        //Serial.println(analogRead(VOLTAGE_PIN));
        doSomeWork( gps.read() );
      }
      int powerDownPeriod = POWER_DOWN_PERIOD;
      // DEBUG_PORT.print(millis());
      // DEBUG_PORT.print(" > ");
      // DEBUG_PORT.print(wokeUp + ((unsigned long)WATCHDOG_RESET * 2000));
      // DEBUG_PORT.println("?");
      if(foundSignal || watchdog <= 0 || millis() > ((unsigned long)WATCHDOG_RESET * 2000)){// wokeUp will give us a rtc timeout. time out if gps serial is stalling
        DEBUG_PORT.println(lastDiagnosticMessage);
        DEBUG_PORT.println(millisTracked);
        millisTracked+= millis();


        if((millisTracked > lastDiagnosticMessage + DIAGNOSTIC_PERIOD && successfulLocks > 0 && locks > 0 /* && (targetReadAddr < currentReadSlot) || targetDiagnosticsReadAddr < currentDiagnosticsSlot*/) || digitalRead(DIAGNOSTICS_OVERRIDE) == HIGH){
          ocean_crawler_diagnostics();
          DEBUG_PORT.println( "uploading to server" );
          lastDiagnosticMessage = millisTracked;
          clearReadingsBuffer();
        }
        //  successfulLocks ++;
        DEBUG_PORT.println( "Sleeping" );
        flash.powerDown();
        // turn off gps
        DEBUG_PORT.flush();
        DEBUG_PORT.end();
        gpsPort.flush();
        //.end();
        digitalWrite(GPS_POWER, LOW);

        // power down 
        esp_sleep_enable_timer_wakeup(POWER_DOWN_PERIOD * 1000000);
        esp_deep_sleep_start();
      }else{
        watchdog --;
      }
      foundSignal = false; // reset until the next power on
    }
}
