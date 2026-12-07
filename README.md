# Feel2See

Upload or draw a picture on the website from any device. The server makes the
21x21 heightmap, the ESP32 on the machine receives it over WiFi and passes it
to the Arduino Mega, which moves the pins. No database, no cloud storage,
no laptop at the machine.

```
Phone / laptop ──> Website + Server (Render, free)
                    makes the heightmap, keeps recent pictures in memory
                          ▲
                          │  WiFi, every 2 s (HTTPS)
                   ESP32 WROOM-32   (esp32/esp32_bridge)
                          │  wires: Serial2 <-> Serial1
                   Arduino Mega     (arduino/megaB)   draws the picture
```

Upload both sketches ONCE. After that every picture travels as data.

## Folders
| Folder | What |
|---|---|
| `server/` | Website (`static/`), API (`app.py`), image processing (`image_processor.py`) |
| `esp32/esp32_bridge/` | ESP32 firmware |
| `arduino/megaB/` | Mega firmware |
| `render.yaml` | Tells Render how to run the website |
| `agent/` | Optional: a laptop over USB instead of the ESP32 (testing) |

## Wiring
| ESP32 | Arduino Mega |
|---|---|
| GPIO17 (TX2) | pin 19 (RX1) |
| GPIO16 (RX2) | pin 18 (TX1) through a divider: TX1 - 1kΩ - GPIO16 - 2kΩ - GND |
| GND | GND |
| VIN | 5V (or power the ESP32 from its own USB) |

## 1. Website online (Render)
1. Push this folder to a GitHub repository (the `.env` file is never uploaded).
2. render.com -> sign in with GitHub -> **New -> Blueprint** -> pick the repository.
3. Render asks for **AGENT_TOKEN**: type a long random text and keep it.
4. Wait for "Live". Your link: `https://<name>.onrender.com`.

## 2. Arduino Mega (once)
Arduino IDE: Library Manager -> "Adafruit PWM Servo Driver Library".
Open `arduino/megaB/megaB.ino`, board "Arduino Mega or Mega 2560", Upload.

## 3. ESP32 (once)
Arduino IDE: Boards Manager -> "esp32 by Espressif Systems"; Library Manager -> "ArduinoJson".
In `esp32_bridge.ino` set:
```
#define DEFAULT_SERVER_URL   "https://<name>.onrender.com"
#define DEFAULT_AGENT_TOKEN  "<same AGENT_TOKEN as on Render>"
```
Board "ESP32 Dev Module", Upload.

## 4. WiFi (no upload needed)
Power on. Connect your phone to WiFi **Feel2See-Setup** (password `feel2see`),
the setup page opens (or go to 192.168.4.1). Pick the WiFi, type its password, Save.
To change it later: press BOOT within 5 s after power-on.
Use a phone hotspot if the venue WiFi needs a login page.

## ESP32 LED (GPIO2)
fast blink = setup page · slow blink = waiting for WiFi/server/Mega · on = ready · pulses = drawing

## Run the website on a laptop (testing)
```
cd server
pip install -r requirements.txt
copy .env.example .env      (set AGENT_TOKEN)
python app.py               -> http://127.0.0.1:5000
```
To let the ESP32 reach it, set its server address to `http://<laptop IP>:5000` on the setup page.

## Good to know
- Pictures and jobs live in the server's memory: they are cleared when the server restarts.
  That's fine: a picture is only needed until it has been drawn.
- Render's free service sleeps after 15 minutes without visits. The ESP32 checks in every
  2 seconds, so it stays awake while the machine is on. When the machine is off, the first
  visit takes up to a minute to wake it.
