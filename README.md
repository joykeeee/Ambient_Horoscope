# Ambient Horoscope

An ambient display where lit acrylic racks for each planet rise and fall to
show how "aligned" today's sky is for a visitor's sun sign. An ESP32 gets the
planets' positions from NASA JPL Horizons and drives each rack with a servo
(servo code still to come).

| Sketch | Planets |
|---|---|
| `Ambient_Horoscope/` | Sun, Moon, Mercury, Venus |
| `Ambient_Horoscope_Seven/` | Sun, Moon, Mercury, Venus, Mars, Jupiter, Saturn |

## How it works
1. The visitor enters their birthday (MM/DD/YYYY). The sketch asks Horizons
   where the Sun was that day to find their sign (default: Capricorn).
2. It fetches each planet's geocentric ecliptic longitude for today
   (Horizons `QUANTITIES='31'`), refreshing hourly.
3. Each planet's sign is compared with the visitor's sign, and the number of
   signs between them sets the rack height (harmony order):

| Height | Aspect | Signs away |
|---|---|---|
| 5 (top) | Trine | 4, 8 |
| 4 | Sextile | 2, 10 |
| 3 | Conjunction | 0, 1, 11 |
| 2 | Square | 3, 9 |
| 1 (bottom) | Opposition | 5, 6, 7 |

### Birth chart mode (`Ambient_Horoscope_Seven` only)
Entering a birthday loads the visitor's birth chart: where all seven planets
were at noon UT that day. Each planet today is then compared with where
*that same planet* was at birth (today's Venus vs birth Venus, and so on), so
two people of the same sign get different readings. The chart is forgotten
after 5 minutes. Typing a sign name instead compares every planet with that
one sign.

## Setup
1. Open a sketch folder in the Arduino IDE with the ESP32 board package installed.
2. Copy `secrets.example.h` to `secrets.h` in that folder and fill in your WiFi.
3. Upload, then open the Serial Monitor at 115200 baud and type a birthday
   or a sign name.
