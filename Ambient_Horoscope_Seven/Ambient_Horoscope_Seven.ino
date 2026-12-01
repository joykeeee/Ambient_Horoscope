/*
  Ambient Horoscope (Seven) — Horizons fetch + aspect logic

  Connects to WiFi (home or Berkeley-IoT), gets today's date from an
  internet time server, asks NASA JPL Horizons for the geocentric ecliptic
  longitude of the seven classical planets (Sun, Moon, Mercury, Venus, Mars,
  Jupiter, Saturn), and works out how high each planet's rack should sit for
  the user's sun sign.

  No servos yet: results are printed to the Serial Monitor (115200 baud).
  Type a birthday as MM/DD/YYYY (e.g. 01/05/2000) into the Serial Monitor:
  the sketch asks Horizons where the Sun was on that day (noon UT) to find
  the user's sign. A sign name (e.g. "Leo") also works for quick testing.
  The default is Capricorn.

  Rack heights (harmony order):
    5 = Trine (top), 4 = Sextile, 3 = Conjunction, 2 = Square, 1 = Opposition
*/

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include "secrets.h"

// ---------- Settings ----------

const unsigned long FETCH_INTERVAL_MS = 60UL * 60UL * 1000UL;  // once an hour
const char* HORIZONS_BASE = "https://ssd.jpl.nasa.gov/api/horizons.api";

// ---------- Planets ----------

struct Planet {
  const char* name;
  const char* horizonsId;   // Horizons COMMAND value
  const char* meaning;      // what the planet represents in astrology
  double longitude;         // ecliptic longitude, degrees 0–360
  bool hasData;             // true once we've received at least one value
};

// What each planet represents in astrology:
// Sun:     core identity, personality, vitality, ego
// Moon:    emotions, instincts, moods, inner self
// Mercury: communication, thinking, learning, travel
// Venus:   love, beauty, relationships, pleasure, values
// Mars:    drive, energy, action, courage, conflict
// Jupiter: growth, luck, abundance, optimism, wisdom
// Saturn:  discipline, responsibility, structure, limits, time
Planet planets[] = {
  { "Sun",     "10",  "identity & personality",    0, false },
  { "Moon",    "301", "emotions & instincts",      0, false },
  { "Mercury", "199", "communication & thinking",  0, false },
  { "Venus",   "299", "love & beauty",             0, false },
  { "Mars",    "499", "drive & action",            0, false },
  { "Jupiter", "599", "growth & luck",             0, false },
  { "Saturn",  "699", "discipline & structure",    0, false },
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

int userSign = 9;  // Capricorn

// ---------- Globals ----------

WiFiMulti wifiMulti;
unsigned long lastFetchMs = 0;
bool fetchedOnce = false;

// ---------- WiFi + time ----------

void connectWiFi() {
  Serial.println("Connecting to WiFi...");
  wifiMulti.addAP(HOME_SSID, HOME_PASSWORD);
  wifiMulti.addAP(CAMPUS_SSID, CAMPUS_PASSWORD);

  while (wifiMulti.run() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("WiFi connected to ");
  Serial.print(WiFi.SSID());
  Serial.print(", IP ");
  Serial.println(WiFi.localIP());
}

// Ask an internet time server for the current time (UTC).
void syncClock() {
  Serial.print("Getting time");
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  while (time(nullptr) < 1700000000) {  // any real date is after Nov 2023
    delay(500);
    Serial.print(".");
  }
  Serial.println(" done.");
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
  WiFiClientSecure client;
  client.setInsecure();  // prototype: skip certificate check (add JPL root CA later)

  HTTPClient http;
  http.setTimeout(20000);
  if (!http.begin(client, buildHorizonsUrl(bodyId, start, stop))) {
    Serial.printf("  %s: could not start request\n", label);
    return false;
  }

  int status = http.GET();
  if (status != HTTP_CODE_OK) {
    Serial.printf("  %s: HTTP error %d\n", label, status);
    http.end();
    return false;
  }

  String body = http.getString();
  http.end();

  double lon;
  if (!parseLongitude(body, lon)) {
    // Horizons can reply 200 OK with an error message instead of data
    Serial.printf("  %s: no data in reply. Start of reply:\n", label);
    Serial.println(body.substring(0, 300));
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
  Serial.println();
  Serial.println("Fetching positions from JPL Horizons...");
  for (int i = 0; i < NUM_PLANETS; i++) {
    if (!fetchLongitude(planets[i]) && planets[i].hasData) {
      Serial.printf("  %s: keeping last known value\n", planets[i].name);
    }
    delay(500);  // be polite to the server between requests
  }
}

// ---------- Aspect logic ----------

int signIndexOf(double longitude) {
  return ((int)floor(longitude / 30.0)) % 12;
}

int rackHeightFor(int planetSign, int userSignIndex) {
  int signsAway = ((planetSign - userSignIndex) % 12 + 12) % 12;
  return HEIGHT_FOR_SIGNS_AWAY[signsAway];
}

void printReport() {
  Serial.println();
  Serial.printf("Planets for %s:\n", SIGNS[userSign]);
  for (int i = 0; i < NUM_PLANETS; i++) {
    Planet& p = planets[i];
    if (!p.hasData) {
      Serial.printf("  %-8s no data yet\n", p.name);
      continue;
    }
    int sign = signIndexOf(p.longitude);
    int height = rackHeightFor(sign, userSign);
    Serial.printf("  %-8s %7.2f deg  %-12s -> height %d (%-11s)  %s\n",
                  p.name, p.longitude, SIGNS[sign],
                  height, ASPECT_FOR_HEIGHT[height], p.meaning);
  }
  Serial.println("Type a birthday (MM/DD/YYYY) or a sign name.");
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

// Find where the Sun was at noon UT on the birthday and use its sign.
// The birthday is only used here and is not stored or printed.
void setSignFromBirthday(int month, int day, int year) {
  int nextDay = day + 1, nextMonth = month, nextYear = year;
  if (nextDay > daysInMonth(month, year)) {
    nextDay = 1;
    if (++nextMonth > 12) { nextMonth = 1; nextYear++; }
  }
  char start[40], stop[40];
  snprintf(start, sizeof(start), "%04d-%02d-%02d 12:00", year, month, day);
  snprintf(stop, sizeof(stop), "%04d-%02d-%02d 12:00", nextYear, nextMonth, nextDay);

  Serial.println("Looking up where the Sun was on that birthday...");
  double sunLon;
  if (WiFi.status() == WL_CONNECTED &&
      fetchLongitudeAt("Birth Sun", "10", String(start), String(stop), sunLon)) {
    userSign = signIndexOf(sunLon);
    Serial.printf("Sun was at %.2f deg -> %s\n", sunLon, SIGNS[userSign]);
  } else {
    userSign = approxSignFromDate(month, day);
    Serial.printf("Couldn't reach Horizons; using date table -> %s\n", SIGNS[userSign]);
  }
  printReport();
}

// ---------- Serial input (stand-in for the physical keypad) ----------

void checkSerialInput() {
  if (!Serial.available()) return;
  String input = Serial.readStringUntil('\n');
  input.trim();
  if (input.length() == 0) return;

  // Birthday
  if (input.indexOf('/') >= 0) {
    int month, day, year;
    if (parseBirthday(input, month, day, year)) {
      setSignFromBirthday(month, day, year);
    } else {
      Serial.println("That isn't a valid birthday. Use MM/DD/YYYY, e.g. 01/05/2000.");
    }
    return;
  }

  // Sign name (handy for testing)
  for (int i = 0; i < 12; i++) {
    if (input.equalsIgnoreCase(SIGNS[i])) {
      userSign = i;
      printReport();
      return;
    }
  }
  Serial.println("Type a birthday as MM/DD/YYYY (e.g. 01/05/2000) or a sign name.");
}

// ---------- Main ----------

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println("Ambient Horoscope (Seven) starting");

  connectWiFi();
  syncClock();
}

void loop() {
  // Reconnect if WiFi dropped
  if (WiFi.status() != WL_CONNECTED) {
    wifiMulti.run();
  }

  if (!fetchedOnce || millis() - lastFetchMs >= FETCH_INTERVAL_MS) {
    if (WiFi.status() == WL_CONNECTED) {
      fetchAllPlanets();
      printReport();
    }
    lastFetchMs = millis();
    fetchedOnce = true;
  }

  checkSerialInput();
}
