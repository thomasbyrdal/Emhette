# Emhette

Emhette is a web API for an Elica range hood. A WeMos D1 Mini (ESP8266) and a Texas Instruments CC1101 radio send the hood the same 433.92 MHz OOK commands as its remote.

On startup the board listens for the remote and prints each button press. Use that to learn the codes for your own remote. The remote repeats every frame three times; that is still one press.

```text
t=<milliseconds since boot> 0x<code>
```

Sketch version: 0.1.1. Startup and the status API both print this same number, which is the version stored in the sketch on GitHub.

## Hardware

| | |
| --- | --- |
| Board | LOLIN (WeMos) D1 R2 & mini (ESP8266) |
| Radio | CC1101, 433.92 MHz |
| Library | RadioLib 7.5.0 |
| Serial | 115200 |

Wire the module to the 3.3 V pin. Never use 5 V.

| CC1101 | WeMos D1 Mini |
| --- | --- |
| GND | G |
| VCC | 3V3 |
| SCK | D5 / GPIO14 |
| MISO | D6 / GPIO12 |
| MOSI | D7 / GPIO13 |
| CSN | D8 / GPIO15 |
| GDO0 | D1 / GPIO5 |
| GDO2 | not connected |

## Setup

Copy `secrets.example.h` to `secrets.h` and fill in the network name, password, and a long API token. `secrets.h` is listed in `.gitignore` and is not part of this repository.

```cpp
#define WIFI_SSID "your-network"
#define WIFI_PASSWORD "your-password"
#define API_TOKEN "a-long-random-string"
```

Open `Emhette.ino` in the Arduino IDE, select the WeMos D1 Mini board, and upload. The serial monitor shows the address it obtained, then the radio, then the sketch version:

```text
192.168.1.40
Radio detected 0x14
Ready - running version(0.1.1)
```

If the CC1101 is missing, the board prints `Radio not detected` and stops. If Wi-Fi does not connect within 20 seconds, it prints `WiFi not connected` and stops. The board also answers to `emhette.local`.

## Over-the-air updates

Once an OTA build is running, later sketches can be uploaded from the Arduino IDE without USB. The network port is `emhette.local`. The upload password is `API_TOKEN` from `secrets.h`, the same token the API uses.

In the Tools menu, choose a 4 MB flash size that includes an OTA slot. The first upload of this build still goes over USB. After the board reboots, the IDE lists `emhette.local` and the next upload can go over the air.

A normal boot still prints the address, `Radio detected`, and `Ready - running version(0.1.1)`. During an upload the serial monitor prints `OTA start`, the percent complete, and `OTA end`. Hood commands are skipped while the upload is in progress. If the upload fails, the radio returns to receive and the API keeps working. If startup halts after Wi-Fi is connected, OTA still answers, so a new sketch can replace it.

## API

Every request needs the header `Authorization: Bearer <API_TOKEN>` from `secrets.h`.

The hood commands are POST, so opening the address in a browser, or a client that prefetches links, cannot turn the light on or move the fan. Status can be read with GET or POST.

| Method | Path | Action |
| --- | --- | --- |
| POST | `/api/light/toggle` | Toggle the hood light (`0x1DFB5`) |
| POST | `/api/fan/increase` | Increase the fan speed (`0x1DF97`) |
| POST | `/api/fan/decrease` | Decrease the fan speed (`0x1DF90`) |
| GET or POST | `/api/status` | Sketch version, radio version, and whether the radio can send and receive |

```bash
curl -X POST http://emhette.local/api/light/toggle \
  -H "Authorization: Bearer a-long-random-string"

curl -X POST http://emhette.local/api/fan/increase \
  -H "Authorization: Bearer a-long-random-string"

curl -X POST http://emhette.local/api/fan/decrease \
  -H "Authorization: Bearer a-long-random-string"

curl http://emhette.local/api/status \
  -H "Authorization: Bearer a-long-random-string"
```

A command that is sent returns:

```json
{"ok":true,"command":"toggleLight","code":"0x1DFB5"}
```

A wrong or missing token returns HTTP 401:

```json
{"ok":false,"error":"unauthorized"}
```

If the radio does not enter transmit mode, the command returns HTTP 500 and `"error":"transmit failed"`.

Status returns the sketch version, the radio chip version, and whether the radio is ready. Wi-Fi is not part of this report, because the call can only arrive when the board is already on the network.

```json
{"ok":true,"version":"0.1.1","radio":"0x14","status":"ready"}
```

If the chip stops answering, `status` is `radio not detected`. If it has left receive, `status` is `radio not receiving`. In both cases `ok` is `false`.

For scripts and Home Assistant, prefer the board IP printed at startup, or map `emhette.local` in `/etc/hosts` or your router's DNS. Curl to `emhette.local` often spends about 5–6 seconds in mDNS namelookup; the same `/api/status` call by IP is usually under a second. To keep the hostname in the URL without mDNS, pass curl `--resolve`:

```bash
curl --resolve emhette.local:80:192.168.1.40 http://emhette.local/api/status \
  -H "Authorization: Bearer a-long-random-string"
```

Command POSTs (`/api/light/toggle`, `/api/fan/increase`, `/api/fan/decrease`) also pause Wi-Fi with `WiFi.shutdown()` while the 433 MHz radio transmits, so those can take several seconds even when you use the IP. That delay is separate from mDNS.
