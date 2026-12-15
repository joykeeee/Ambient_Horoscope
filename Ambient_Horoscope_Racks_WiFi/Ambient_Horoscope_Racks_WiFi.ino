/*
  Ambient Horoscope (Racks, Wi-Fi) — Horizons fetch + aspect logic + servo racks

  Visitors connect over Wi-Fi, with no cable and no Bluetooth: the board
  makes its own Wi-Fi network, AP_NAME ("Ambient Horoscope"). A visitor joins
  it on their phone or laptop and the website pops up (or they open
  http://192.168.4.1). The board serves the website itself (web_page.h,
  made from ../index.html by make_web_page.py), takes the birthday from it,
  and sends its replies back. At the same time it stays on your home /
  Berkeley-IoT Wi-Fi (secrets.h) to reach NASA.

  Connects to WiFi (home or Berkeley-IoT), gets today's date from an
  internet time server, asks NASA JPL Horizons for the geocentric ecliptic
  longitude of the seven classical planets (Sun, Moon, Mercury, Venus, Mars,
  Jupiter, Saturn), works out how high each planet's rack should sit for the
  visitor, and moves that planet's rack with a micro servo.

  Birth chart mode: type a birthday as MM/DD/YYYY. The sketch asks Horizons
  where all seven planets were on that day (noon UT) and compares each planet
  today with where THAT planet was at birth (today's Venus vs birth Venus,
  etc.), so two people of the same sign get different readings. After
  VISITOR_TIMEOUT_MS the chart is forgotten and every rack goes back down
  to level 1.

  Sign mode: type a sign name (e.g. "Leo") and every planet is compared with
  that one sign. This also goes back to level 1 after VISITOR_TIMEOUT_MS.

  Resting: at start-up and between visitors every rack sits at level 1.
  The hourly NASA update only moves the racks while a visitor's reading
  is showing.

  Rack hardware: micro servo -> 40-tooth, module 1 pinion (40 mm pitch
  diameter) -> 100 mm rack. 15 mm per level, 5 levels (0–60 mm).

  All seven planets have a rack. To disconnect one (e.g. while testing),
  set its servo pin to -1 in the planets[] list.

  Serial Monitor (115200 baud, Newline) or the website over Wi-Fi:
    MM/DD/YYYY  e.g. 01/05/2000  -> reads the birth chart, racks move
    Leo         any sign name    -> compares with one sign, racks move
    L1 .. L5                     -> force every connected rack to a level
                                    (for checking the mechanism)

  Rack heights (harmony order):
    5 = Trine (top), 4 = Sextile, 3 = Conjunction, 2 = Square, 1 = Opposition
*/

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <ESP32Servo.h>
#include <WebServer.h>    // built into the ESP32 board package
#include <DNSServer.h>    // built into the ESP32 board package
#include "secrets.h"
#include "web_page.h"     // the website, made by make_web_page.py

// ---------- Visitor Wi-Fi ----------
// The board's own network, for visitors. Leave AP_PASSWORD empty for an open
// network (easiest for visitors), or set 8+ characters to require a password.
const char* AP_NAME     = "Ambient Horoscope";
const char* AP_PASSWORD = "";

WebServer server(80);
DNSServer dnsServer;       // answers every name with this board, so phones show the page
bool webStarted = false;

// Lines the website has sent (birthday, sign, L1-L5), waiting for loop().
const int INPUT_QUEUE = 4;
String inputQueue[INPUT_QUEUE];
int inputHead = 0, inputCount = 0;

// Everything the sketch prints goes through Out. It goes to the USB Serial
// Monitor, and each finished line is also kept in a small buffer that the
// website reads over Wi-Fi (GET /api/lines).
const int LOG_LINES    = 120;
const int LOG_LINE_LEN = 160;
char logLines[LOG_LINES][LOG_LINE_LEN];
uint32_t logNext = 0;      // number of the next line to be stored

class WebOut : public Print {
public:
  size_t write(uint8_t c) override {
    Serial.write(c);
    if (c == '\r') return 1;
    if (c == '\n') { endLine(); return 1; }
    if (len >= LOG_LINE_LEN - 1) endLine();
    line[len++] = (char)c;
    return 1;
  }
  size_t write(const uint8_t* buf, size_t n) override {
    for (size_t i = 0; i < n; i++) write(buf[i]);
    return n;
  }
  void flush() override {
    Serial.flush();
  }
private:
  char line[LOG_LINE_LEN];
  size_t len = 0;
  void endLine() {
    if (len > 0) {
      memcpy(logLines[logNext % LOG_LINES], line, len);
      logLines[logNext % LOG_LINES][len] = '\0';
      logNext++;
    }
    len = 0;
  }
};
WebOut Out;

// Answers the website during long waits (defined in the Website section).
void keepWebAlive();

// ---------- Settings ----------

const unsigned long FETCH_INTERVAL_MS = 60UL * 60UL * 1000UL;  // once an hour
const unsigned long VISITOR_TIMEOUT_MS = 5UL * 60UL * 1000UL;  // forget a birth chart after 5 min
const char* HORIZONS_BASE = "https://ssd.jpl.nasa.gov/api/horizons.api";

// ---------- Rack / servo settings ----------

const float PINION_PITCH_DIA_MM = 40.0;   // module 1 x 40 teeth
const float LEVEL_STEP_MM       = 15.0;   // height per level
const int   NUM_LEVELS          = 5;      // level 1 = 0 mm ... level 5 = 60 mm
const int   MOVE_DELAY_MS       = 10;     // bigger = slower, smoother movement
// Same pulse range as the Arduino Servo library, so angles match the earlier test
const int   MIN_PULSE_US        = 544;
const int   MAX_PULSE_US        = 2400;

// ---------- Planets ----------

struct Planet {
  const char* name;
  const char* horizonsId;   // Horizons COMMAND value
  const char* meaning;      // what the planet represents in astrology
  int servoPin;             // GPIO for this planet's rack servo, -1 = no rack yet
  double longitude;         // today's ecliptic longitude, degrees 0–360
  bool hasData;             // true once we've received today's value
  double natalLongitude;    // where it was at the visitor's birth (noon UT)
  bool hasNatal;            // true while a visitor's birth chart is loaded
};

// What each planet represents in astrology:
// Sun:     core identity, personality, vitality, ego
// Moon:    emotions, instincts, moods, inner self
// Mercury: communication, thinking, learning, travel
// Venus:   love, beauty, relationships, pleasure, values
// Mars:    drive, energy, action, courage, conflict
// Jupiter: growth, luck, abundance, optimism, wisdom
// Saturn:  discipline, responsibility, structure, limits, time
//
// Servo pins (Adafruit Feather ESP32 V2):
//   Sun 13, Moon 14, Mercury 27, Venus 26 (A0), Mars 25 (A1), Jupiter 33, Saturn 32
// Avoid 12 and 15 (can stop the board booting) and A2/A3/A4 (input only).
// The Sun must stay first: its birth position sets the visitor's sun sign.
Planet planets[] = {
  { "Sun",     "10",  "identity & personality",   13, 0, false, 0, false },
  { "Moon",    "301", "emotions & instincts",     14, 0, false, 0, false },
  { "Mercury", "199", "communication & thinking", 27, 0, false, 0, false },
  { "Venus",   "299", "love & beauty",            26, 0, false, 0, false },  // board label A0
  { "Mars",    "499", "drive & action",           25, 0, false, 0, false },  // board label A1
  { "Jupiter", "599", "growth & luck",            33, 0, false, 0, false },
  { "Saturn",  "699", "discipline & structure",   32, 0, false, 0, false },
};
const int NUM_PLANETS = sizeof(planets) / sizeof(planets[0]);

// ---------- Zodiac ----------

const char* SIGNS[12] = {
  "Aries", "Taurus", "Gemini", "Cancer", "Leo", "Virgo",
  "Libra", "Scorpio", "Sagittarius", "Capricorn", "Aquarius", "Pisces"
};

// signs_away (0–11) -> rack height (1–5), with minor aspects snapped:
//   0,1,11 Conjunction | 2,10 Sextile | 3,9 Square | 4,8 Trine | 5,6,7 Opposition
const int HEIGHT_FOR_SIGNS_AWAY[12] = { 3, 3, 4, 2, 5, 1, 1, 1, 5, 2, 4, 3 };

const char* ASPECT_FOR_HEIGHT[6] = {
  "", "Opposition", "Square", "Conjunction", "Sextile", "Trine"
};

const int DEFAULT_SIGN = 9;  // Capricorn
int userSign = DEFAULT_SIGN;   // the visitor's sun sign
bool resting = true;           // true = no visitor, racks wait at level 1

// ---------- Globals ----------

WiFiMulti wifiMulti;
unsigned long lastFetchMs = 0;
bool fetchedOnce = false;
unsigned long lastWiFiTryMs = 0;
WiFiClientSecure horizonsClient;   // kept open so all 7 lookups share one secure connection
bool chartLoaded = false;        // a visitor's birth chart is in use
unsigned long chartLoadedMs = 0;

Servo rackServos[NUM_PLANETS];
int currentAngle[NUM_PLANETS];
int targetAngle[NUM_PLANETS];

// Per-servo correction in degrees, same order as planets[]:
//                       Sun Moon Merc Ven Mars Jup Sat
int TRIM_DEG[NUM_PLANETS] = { 0,  0,   0,  0,   0,  0,  0 };

// ---------- Racks (servo + pinion) ----------

// Send an angle to one rack's servo, with that servo's trim added.
void writeRack(int i, int angle) {
  rackServos[i].write(constrain(angle + TRIM_DEG[i], 0, 180));
}

// Rack height (mm) -> servo angle (deg)
float heightToAngle(float heightMM) {
  return (heightMM * 180.0) / (PI * (PINION_PITCH_DIA_MM / 2.0));
}

// Servo angle (deg) -> rack height (mm)
float angleToHeight(float angle) {
  return (angle / 180.0) * PI * (PINION_PITCH_DIA_MM / 2.0);
}

// Level 1–5 -> servo angle (0, 43, 86, 129, 172 deg)
int levelToAngle(int level) {
  level = constrain(level, 1, NUM_LEVELS);
  return round(heightToAngle((level - 1) * LEVEL_STEP_MM));
}

bool hasRack(int i) {
  return planets[i].servoPin >= 0;
}

// Called AFTER WiFi is connected: WiFi start-up and a servo jumping to 0
// at the same moment draw too much power over USB and reset the ESP32.
void setupRacks() {
  for (int i = 0; i < NUM_PLANETS; i++) {
    currentAngle[i] = 0;
    targetAngle[i] = 0;
    if (!hasRack(i)) continue;
    Out.printf("%s rack on GPIO %d, starting at level 1\n",
                  planets[i].name, planets[i].servoPin);
    Out.flush();
    rackServos[i].setPeriodHertz(50);
    rackServos[i].attach(planets[i].servoPin, MIN_PULSE_US, MAX_PULSE_US);
    writeRack(i, 0);          // start at the bottom (level 1)
    for (int t = 0; t < 10; t++) {   // let this servo finish moving before the next one
      keepWebAlive();
      delay(100);
    }
    Out.printf("%s rack ready\n", planets[i].name);
  }
}

// Move every rack toward its target at the same time, 1 degree per step.
void moveRacksSmooth() {
  bool moving = true;
  while (moving) {
    moving = false;
    for (int i = 0; i < NUM_PLANETS; i++) {
      if (!hasRack(i) || currentAngle[i] == targetAngle[i]) continue;
      currentAngle[i] += (targetAngle[i] > currentAngle[i]) ? 1 : -1;
      writeRack(i, currentAngle[i]);
      moving = true;
    }
    if (moving) {
      keepWebAlive();
      delay(MOVE_DELAY_MS);
    }
  }
}

// Forward declarations (defined in the aspect logic section)
int signIndexOf(double longitude);
int rackHeightFor(int planetSign, int userSignIndex);
int referenceSignFor(const Planet& p);

// Set each connected rack to its planet's height for the current visitor.
void updateRacks() {
  for (int i = 0; i < NUM_PLANETS; i++) {
    if (!hasRack(i) || !planets[i].hasData) continue;
    int height = rackHeightFor(signIndexOf(planets[i].longitude),
                               referenceSignFor(planets[i]));
    targetAngle[i] = levelToAngle(height);
  }
  moveRacksSmooth();

  for (int i = 0; i < NUM_PLANETS; i++) {
    if (!hasRack(i)) continue;
    Out.printf("  %s rack -> %d deg (%.1f mm)\n", planets[i].name,
                  currentAngle[i], angleToHeight(currentAngle[i]));
  }
}

// Manual test: put every connected rack at one level.
void setAllRacksToLevel(int level) {
  for (int i = 0; i < NUM_PLANETS; i++) {
    if (hasRack(i)) targetAngle[i] = levelToAngle(level);
  }
  moveRacksSmooth();
  Out.printf("All racks at level %d (%d deg, %.0f mm)\n", level,
                levelToAngle(level), (level - 1) * LEVEL_STEP_MM);
}

// ---------- WiFi + time ----------

// Why the router last turned us away (filled in by a WiFi event)
volatile int lastWiFiReason = 0;

// List the WiFi networks the board can see (it only sees 2.4 GHz ones),
// marking the ones from secrets.h.
void listNetworks() {
  int n = WiFi.scanNetworks();
  Out.printf("WiFi networks this board can see: %d\n", n < 0 ? 0 : n);
  bool found = false;
  for (int i = 0; i < n && i < 20; i++) {
    bool mine = WiFi.SSID(i) == HOME_SSID || WiFi.SSID(i) == CAMPUS_SSID;
    found = found || mine;
    Out.printf("  %-32s signal %d dBm%s\n", WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i),
               mine ? "   <-- in secrets.h" : "");
  }
  if (!found) {
    Out.println("Neither network in secrets.h is in that list: check the spelling,");
    Out.println("or the network is 5 GHz only / out of range.");
  }
  WiFi.scanDelete();
}

// A plain-English reason why WiFi isn't connected.
const char* wifiProblem() {
  if (String(HOME_SSID) == "YourHomeNetworkName" && String(CAMPUS_PASSWORD).length() == 0)
    return "secrets.h still has the example network names - fill in your WiFi";
  switch (lastWiFiReason) {
    case WIFI_REASON_NO_AP_FOUND:
      return "network not found - check the name in secrets.h and that it is 2.4 GHz";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_EXPIRE:
      return "the network rejected the password (for Berkeley-IoT: the password must be the one made for this board's MAC address)";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_ASSOC_NOT_AUTHED:
      return "the network refused this board (for Berkeley-IoT: is its MAC address registered?)";
    default: break;
  }
  switch (WiFi.status()) {
    case WL_NO_SSID_AVAIL:   return "network not found - check the name in secrets.h and that it is 2.4 GHz";
    case WL_CONNECT_FAILED:  return "could not join - check the password in secrets.h";
    case WL_CONNECTION_LOST: return "connection lost";
    default:                 return "check the name and password in secrets.h, and that the network is 2.4 GHz";
  }
}

bool timeStarted = false;

void wifiConnected() {
  if (!timeStarted) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");   // ask an internet time server
    timeStarted = true;
  }
  // Lower WiFi transmit power: its current spikes plus a servo starting up
  // are more than USB power can handle. Fine when the router is nearby.
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  Out.print("WiFi connected to ");
  Out.print(WiFi.SSID());
  Out.print(", IP ");
  Out.println(WiFi.localIP());
}

// Try to join WiFi for up to timeoutMs, printing progress as whole lines.
// Returns false if it didn't connect; loop() keeps trying in the background.
bool connectWiFi(unsigned long timeoutMs) {
  Out.println("Connecting to WiFi...");
  unsigned long startMs = millis(), lastNoteMs = millis();
  delay(100);              // the radio was started (AP + STA) in startVisitorWiFi()
  Out.printf("This board's MAC address: %s\n", WiFi.macAddress().c_str());
  listNetworks();          // scan before trying to join (a scan while joining finds nothing)
  while (millis() - startMs < timeoutMs) {
    if (wifiMulti.run(10000) == WL_CONNECTED) {
      wifiConnected();
      return true;
    }
    keepWebAlive();
    if (millis() - lastNoteMs >= 5000) {
      Out.printf("Still connecting to WiFi (%lus): %s\n", (millis() - startMs) / 1000, wifiProblem());
      if (lastWiFiReason)
        Out.printf("  (router's reason code %d: %s)\n", lastWiFiReason,
                   WiFi.STA.disconnectReasonName((wifi_err_reason_t)lastWiFiReason));
      lastNoteMs = millis();
    }
    delay(250);
  }
  Out.printf("No WiFi yet: %s. Will keep trying; L1-L5 still work.\n", wifiProblem());
  return false;
}

bool clockOk() {
  return time(nullptr) > 1700000000;   // any real date is after Nov 2023
}

// Wait up to timeoutMs for the internet time server (it keeps syncing in the
// background after this, as soon as WiFi is up).
void syncClock(unsigned long timeoutMs) {
  if (WiFi.status() != WL_CONNECTED) return;
  Out.println("Getting time...");
  unsigned long startMs = millis();
  while (!clockOk() && millis() - startMs < timeoutMs) {
    keepWebAlive();
    delay(250);
  }
  Out.println(clockOk() ? "Time: done." : "Time: no answer yet (does this WiFi need a login page?). Will keep trying.");
}

// Format a UTC time as YYYY-MM-DD.
String dateString(time_t t) {
  struct tm tmUtc;
  gmtime_r(&t, &tmUtc);
  char buf[11];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &tmUtc);
  return String(buf);
}

// ---------- Horizons ----------

// Times like "2000-01-05 12:00" contain a space, which must be sent as %20.
String encodeSpaces(String s) {
  s.replace(" ", "%20");
  return s;
}

// start/stop are "YYYY-MM-DD" or "YYYY-MM-DD HH:MM" (UTC).
String buildHorizonsUrl(const char* bodyId, const String& start, const String& stop) {
  // %27 = single quote, %20 = space, %40 = @
  String url = HORIZONS_BASE;
  url += "?format=text";
  url += "&COMMAND=%27" + String(bodyId) + "%27";
  url += "&EPHEM_TYPE=%27OBSERVER%27";
  url += "&CENTER=%27500%40399%27";         // Earth's center
  url += "&QUANTITIES=%2731%27";            // observer ecliptic lon & lat
  url += "&START_TIME=%27" + encodeSpaces(start) + "%27";
  url += "&STOP_TIME=%27" + encodeSpaces(stop) + "%27";
  url += "&STEP_SIZE=%271%20d%27";
  url += "&OBJ_DATA=%27NO%27";
  url += "&MAKE_EPHEM=%27YES%27";
  url += "&CSV_FORMAT=%27YES%27";
  return url;
}

// Is this CSV field a number? (Flag columns hold letters or are blank.)
bool parseNumber(const String& field, double& out) {
  String s = field;
  s.trim();
  if (s.length() == 0) return false;
  char* end;
  out = strtod(s.c_str(), &end);
  return *end == '\0';
}

// Pull ObsEcLon out of the first data row between $$SOE and $$EOE.
// Row looks roughly like: " 2026-Nov-30 00:00, , , 248.1234, -0.0001,"
bool parseLongitude(const String& body, double& longitude) {
  int soe = body.indexOf("$$SOE");
  if (soe < 0) return false;

  int lineStart = body.indexOf('\n', soe);
  if (lineStart < 0) return false;
  lineStart++;
  int lineEnd = body.indexOf('\n', lineStart);
  if (lineEnd < 0) return false;
  String row = body.substring(lineStart, lineEnd);

  // Skip the date (field 0) and any blank/letter flag fields;
  // the first number after that is the longitude.
  int fieldStart = row.indexOf(',');
  while (fieldStart >= 0) {
    int fieldEnd = row.indexOf(',', fieldStart + 1);
    String field = (fieldEnd < 0) ? row.substring(fieldStart + 1)
                                  : row.substring(fieldStart + 1, fieldEnd);
    if (parseNumber(field, longitude)) return true;
    fieldStart = fieldEnd;
  }
  return false;
}

// Ask Horizons for one body's longitude at the first time in [start, stop].
// `label` is only used in error messages.
bool fetchLongitudeAt(const char* label, const char* bodyId,
                      const String& start, const String& stop, double& lonOut) {
  horizonsClient.setInsecure();  // prototype: skip certificate check (add JPL root CA later)
  String url = buildHorizonsUrl(bodyId, start, stop);

  HTTPClient http;
  http.setTimeout(20000);
  http.setReuse(true);           // keep the secure connection open for the next planet
  int status = -1;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!http.begin(horizonsClient, url)) {
      Out.printf("  %s: could not start request\n", label);
      return false;
    }
    status = http.GET();
    if (status > 0) break;
    // The kept-open connection had gone stale: close it and try once more
    http.end();
    horizonsClient.stop();
  }
  if (status != HTTP_CODE_OK) {
    Out.printf("  %s: HTTP error %d\n", label, status);
    http.end();
    return false;
  }

  String body = http.getString();
  http.end();

  double lon;
  if (!parseLongitude(body, lon)) {
    // Horizons can reply 200 OK with an error message instead of data
    Out.printf("  %s: no data in reply. Start of reply:\n", label);
    Out.println(body.substring(0, 300));
    return false;
  }

  lon = fmod(lon, 360.0);
  if (lon < 0) lon += 360.0;
  lonOut = lon;
  return true;
}

// Today's position of one planet.
bool fetchLongitude(Planet& p) {
  time_t now = time(nullptr);
  double lon;
  if (!fetchLongitudeAt(p.name, p.horizonsId,
                        dateString(now), dateString(now + 24 * 60 * 60), lon)) {
    return false;
  }
  p.longitude = lon;
  p.hasData = true;
  return true;
}

void fetchAllPlanets() {
  Out.println();
  Out.println("Fetching positions from JPL Horizons...");
  unsigned long startMs = millis();
  for (int i = 0; i < NUM_PLANETS; i++) {
    if (fetchLongitude(planets[i])) {
      Out.printf("  %s ok (%d/%d)\n", planets[i].name, i + 1, NUM_PLANETS);
    } else if (planets[i].hasData) {
      Out.printf("  %s: keeping last known value\n", planets[i].name);
    }
    keepWebAlive();
    delay(100);  // be polite to the server between requests
  }
  horizonsClient.stop();   // free the memory until next time
  Out.printf("Sky updated in %.1f s\n", (millis() - startMs) / 1000.0);
}

// ---------- Aspect logic ----------

int signIndexOf(double longitude) {
  return ((int)floor(longitude / 30.0)) % 12;
}

int rackHeightFor(int planetSign, int userSignIndex) {
  int signsAway = ((planetSign - userSignIndex) % 12 + 12) % 12;
  return HEIGHT_FOR_SIGNS_AWAY[signsAway];
}

// What each planet is compared against: its own birth sign when a birth
// chart is loaded, otherwise the visitor's sun sign.
int referenceSignFor(const Planet& p) {
  return p.hasNatal ? signIndexOf(p.natalLongitude) : userSign;
}

void printReport() {
  Out.println();
  if (chartLoaded) {
    Out.printf("Today's sky vs your birth chart (Sun in %s):\n", SIGNS[userSign]);
  } else {
    Out.printf("Today's sky vs %s:\n", SIGNS[userSign]);
  }
  for (int i = 0; i < NUM_PLANETS; i++) {
    Planet& p = planets[i];
    if (!p.hasData) {
      Out.printf("  %-8s no data yet\n", p.name);
      continue;
    }
    int sign = signIndexOf(p.longitude);
    int ref = referenceSignFor(p);
    int height = rackHeightFor(sign, ref);
    Out.printf("  %-8s today %-11s vs %s %-11s -> height %d (%-11s)  %s%s\n",
                  p.name, SIGNS[sign], p.hasNatal ? "birth" : "sign ", SIGNS[ref],
                  height, ASPECT_FOR_HEIGHT[height], p.meaning,
                  hasRack(i) ? "" : "  [no rack yet]");
  }
}

// Forget the visitor's birth chart.
void clearChart() {
  for (int i = 0; i < NUM_PLANETS; i++) planets[i].hasNatal = false;
  chartLoaded = false;
}

// Print the report and move the racks to match. Called whenever the
// visitor's chart/sign or the planet positions change.
void showResult() {
  printReport();
  Out.println("Moving racks...");
  updateRacks();
  Out.println("Type a birthday (MM/DD/YYYY), a sign name, or L1-L5.");
}

// ---------- Birthday -> sun sign ----------

bool isLeapYear(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int daysInMonth(int month, int year) {
  const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  return (month == 2 && isLeapYear(year)) ? 29 : days[month - 1];
}

bool allDigits(const String& s) {
  if (s.length() == 0) return false;
  for (unsigned int i = 0; i < s.length(); i++) {
    if (!isDigit(s[i])) return false;
  }
  return true;
}

// Parse "MM/DD/YYYY" (single-digit month/day also accepted).
// Returns false unless it's a real date between 1900 and today.
bool parseBirthday(const String& s, int& month, int& day, int& year) {
  int a = s.indexOf('/');
  int b = s.indexOf('/', a + 1);
  if (a < 0 || b < 0 || s.indexOf('/', b + 1) >= 0) return false;

  String ms = s.substring(0, a);
  String ds = s.substring(a + 1, b);
  String ys = s.substring(b + 1);
  if (!allDigits(ms) || !allDigits(ds) || !allDigits(ys) || ys.length() != 4) return false;

  month = ms.toInt();
  day = ds.toInt();
  year = ys.toInt();
  if (year < 1900 || month < 1 || month > 12) return false;
  if (day < 1 || day > daysInMonth(month, year)) return false;

  // Not in the future
  time_t now = time(nullptr);
  struct tm t;
  gmtime_r(&now, &t);
  long todayKey = (t.tm_year + 1900) * 10000L + (t.tm_mon + 1) * 100L + t.tm_mday;
  long birthKey = year * 10000L + month * 100L + day;
  return birthKey <= todayKey;
}

// Fallback when Horizons can't be reached: typical sign start dates.
// Can be off by a day for birthdays right on the edge of a sign.
int approxSignFromDate(int month, int day) {
  // In each month, the day the next sign begins, and which sign that is.
  const int cutoffDay[12]  = { 20, 19, 21, 20, 21, 21, 23, 23, 23, 23, 22, 22 };
  const int signAfter[12]  = { 10, 11,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9 };
  int s = signAfter[month - 1];
  return (day >= cutoffDay[month - 1]) ? s : (s + 11) % 12;
}

// Load the visitor's birth chart: where all seven planets were at noon UT on
// their birthday. The birthday itself is not stored or printed; the chart is
// kept only until VISITOR_TIMEOUT_MS or the next visitor.
void setChartFromBirthday(int month, int day, int year) {
  int nextDay = day + 1, nextMonth = month, nextYear = year;
  if (nextDay > daysInMonth(month, year)) {
    nextDay = 1;
    if (++nextMonth > 12) { nextMonth = 1; nextYear++; }
  }
  char start[40], stop[40];
  snprintf(start, sizeof(start), "%04d-%02d-%02d 12:00", year, month, day);
  snprintf(stop, sizeof(stop), "%04d-%02d-%02d 12:00", nextYear, nextMonth, nextDay);

  if (WiFi.status() != WL_CONNECTED || !clockOk()) {
    Out.printf("No WiFi, so the birth chart can't be read yet (%s).\n",
               WiFi.status() != WL_CONNECTED ? wifiProblem() : "waiting for the time server");
    Out.println("Type a birthday (MM/DD/YYYY), a sign name, or L1-L5.");
    return;
  }

  clearChart();
  Out.println("Reading your birth chart from JPL Horizons...");
  unsigned long startMs = millis();
  int loaded = 0;
  for (int i = 0; i < NUM_PLANETS; i++) {
    Planet& p = planets[i];
    double lon;
    if (fetchLongitudeAt(p.name, p.horizonsId, String(start), String(stop), lon)) {
      p.natalLongitude = lon;
      p.hasNatal = true;
      loaded++;
      Out.printf("  %s ok (%d/%d)\n", p.name, i + 1, NUM_PLANETS);
    }
    keepWebAlive();
    delay(100);  // be polite to the server between requests
  }
  horizonsClient.stop();
  Out.printf("Birth chart read in %.1f s\n", (millis() - startMs) / 1000.0);

  // Sun sign: from the birth Sun if we got it, otherwise the date table.
  Planet& sun = planets[0];
  if (sun.hasNatal) {
    userSign = signIndexOf(sun.natalLongitude);
  } else {
    userSign = approxSignFromDate(month, day);
    Out.println("Couldn't get the birth Sun; using the date table for the sign.");
  }

  // Any planet we couldn't fetch is compared with the sun sign instead.
  if (loaded < NUM_PLANETS) {
    Out.printf("Loaded %d of %d birth positions; the rest use the sun sign.\n",
                  loaded, NUM_PLANETS);
  }

  chartLoaded = loaded > 0;
  chartLoadedMs = millis();
  resting = false;
  showResult();
}

// ---------- Website over Wi-Fi ----------

// Answer the website (and the visitor Wi-Fi's DNS) during long waits, so the
// page doesn't freeze while the racks move or NASA is being asked.
void keepWebAlive() {
  if (!webStarted) return;
  dnsServer.processNextRequest();
  server.handleClient();
}

bool queueInput(const String& text) {
  if (inputCount == INPUT_QUEUE) return false;
  inputQueue[(inputHead + inputCount) % INPUT_QUEUE] = text;
  inputCount++;
  return true;
}

bool takeInput(String& text) {
  if (inputCount == 0) return false;
  text = inputQueue[inputHead];
  inputHead = (inputHead + 1) % INPUT_QUEUE;
  inputCount--;
  return true;
}

// GET /  -> the website (stored gzip-compressed in web_page.h)
void handleRoot() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html; charset=utf-8", (const char*)WEB_PAGE_GZ, WEB_PAGE_GZ_LEN);
}

// GET /api/lines?since=N  -> the number of the next line, then every line
// printed since line N. since=-1 just asks for the number.
void handleLines() {
  long since = server.hasArg("since") ? server.arg("since").toInt() : -1;
  uint32_t oldest = logNext > LOG_LINES ? logNext - LOG_LINES : 0;
  uint32_t from;
  if (since < 0) from = logNext;                         // first call
  else if ((uint32_t)since > logNext) from = oldest;     // the board restarted
  else from = max((uint32_t)since, oldest);

  String body = String(logNext) + "\n";
  for (uint32_t n = from; n < logNext; n++) {
    body += logLines[n % LOG_LINES];
    body += "\n";
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", body);
}

// POST /api/send  (body: one line, e.g. 01/05/2000)  -> handled in loop()
void handleSend() {
  String text = server.arg("plain");
  text.trim();
  if (text.length() == 0 || text.length() > 40) {
    server.send(400, "text/plain", "Send one short line, e.g. 01/05/2000");
    return;
  }
  if (!queueInput(text)) {
    server.send(503, "text/plain", "Busy, try again in a moment");
    return;
  }
  server.send(200, "text/plain", "ok");
}

// Anything else: a phone checking "am I online?" after joining the visitor
// Wi-Fi gets sent to the website, which makes the phone pop it up.
void handleNotFound() {
  String ip = WiFi.softAPIP().toString();
  if (server.hostHeader() != ip) {
    server.sendHeader("Location", "http://" + ip + "/");
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// Start the board's own Wi-Fi network, its DNS and the website.
void startVisitorWiFi() {
  WiFi.mode(WIFI_AP_STA);   // visitor network (AP) + home/campus Wi-Fi (STA) together
  bool ok = strlen(AP_PASSWORD) >= 8 ? WiFi.softAP(AP_NAME, AP_PASSWORD)
                                     : WiFi.softAP(AP_NAME);
  if (!ok) {
    Out.println("Visitor Wi-Fi could not start (USB still works)");
    return;
  }
  delay(100);
  dnsServer.start(53, "*", WiFi.softAPIP());
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/lines", HTTP_GET, handleLines);
  server.on("/api/send", HTTP_POST, handleSend);
  server.onNotFound(handleNotFound);
  server.begin();
  webStarted = true;
  Out.printf("Visitor Wi-Fi \"%s\" is on: join it, then open http://%s\n",
             AP_NAME, WiFi.softAPIP().toString().c_str());
}

// ---------- Input from USB Serial or the website (stand-in for the physical keypad) ----------

void checkInput() {
  String input;
  if (Serial.available()) {
    input = Serial.readStringUntil('\n');
  } else if (!takeInput(input)) {
    return;
  }
  input.trim();
  if (input.length() == 0) return;

  // Birthday
  if (input.indexOf('/') >= 0) {
    int month, day, year;
    if (parseBirthday(input, month, day, year)) {
      setChartFromBirthday(month, day, year);
    } else {
      Out.println("That isn't a valid birthday. Use MM/DD/YYYY, e.g. 01/05/2000.");
    }
    return;
  }

  // Manual rack test: L1 .. L5
  if (input.length() == 2 && (input[0] == 'L' || input[0] == 'l') && isDigit(input[1])) {
    int level = input[1] - '0';
    if (level >= 1 && level <= NUM_LEVELS) {
      setAllRacksToLevel(level);
    } else {
      Out.println("Level must be L1 to L5.");
    }
    return;
  }

  // Sign name (handy for testing)
  for (int i = 0; i < 12; i++) {
    if (input.equalsIgnoreCase(SIGNS[i])) {
      clearChart();
      userSign = i;
      chartLoadedMs = millis();
      resting = false;
      showResult();
      return;
    }
  }
  Out.println("Type a birthday as MM/DD/YYYY (e.g. 01/05/2000), a sign name, or L1-L5.");
}

// ---------- Main ----------

void setup() {
  Serial.begin(115200);
  delay(1000);
  Out.println();
  Out.println("Ambient Horoscope (Racks, Wi-Fi) starting");

  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    lastWiFiReason = info.wifi_sta_disconnected.reason;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // Visitor Wi-Fi first, so the website is up while the board starts.
  startVisitorWiFi();

  wifiMulti.addAP(HOME_SSID, HOME_PASSWORD);
  wifiMulti.addAP(CAMPUS_SSID, CAMPUS_PASSWORD);
  connectWiFi(45000);   // give up after 45 s; loop() keeps trying
  lastWiFiTryMs = millis();
  syncClock(15000);

  delay(500);      // let WiFi settle before the servos draw power
  setupRacks();
  Out.println("Ready.");
  Out.println("Type a birthday (MM/DD/YYYY), a sign name, or L1-L5.");
}

void loop() {
  keepWebAlive();

  // (Re)connect WiFi every 60 s while it is down. Each try pauses the website
  // for a few seconds, so don't try too often.
  if (WiFi.status() != WL_CONNECTED && millis() - lastWiFiTryMs >= 60000) {
    if (wifiMulti.run(10000) == WL_CONNECTED) {
      wifiConnected();
    } else {
      Out.printf("Still no WiFi: %s\n", wifiProblem());
    }
    lastWiFiTryMs = millis();
  }

  // Get today's sky as soon as WiFi and the clock are ready, then once an hour
  if ((!fetchedOnce || millis() - lastFetchMs >= FETCH_INTERVAL_MS) &&
      WiFi.status() == WL_CONNECTED && clockOk()) {
    fetchAllPlanets();
    if (resting) {
      Out.println("Racks resting at level 1.");
      Out.println("Type a birthday (MM/DD/YYYY), a sign name, or L1-L5.");
    } else {
      showResult();
    }
    lastFetchMs = millis();
    fetchedOnce = true;
  }

  // Forget the visitor's reading after a while and lower every rack to level 1
  if (!resting && millis() - chartLoadedMs >= VISITOR_TIMEOUT_MS) {
    clearChart();
    userSign = DEFAULT_SIGN;
    resting = true;
    Out.println();
    Out.println("Visitor timed out; racks back to level 1.");
    setAllRacksToLevel(1);
    Out.println("Type a birthday (MM/DD/YYYY), a sign name, or L1-L5.");
  }

  checkInput();
}
