# Prompt for Fable in CODESYS (MCP): serial ports over MQTT

Open the CODESYS project of the PFC200 (192.168.1.17) in the CODESYS IDE,
enable *Tools > Enable MCP Server*, and paste everything below the line into
Fable.

---

## Goal

Build serial communication in this CODESYS application on **both serial
ports of the node**, through MQTT, with the **standard WAGO function blocks**
wherever they fit:

1. **COM1** of the controller (RS-485 on this node);
2. the **750-652** serial interface module on the KBUS.

The application must also be able to **change the serial settings** (baud
rate, format, frame gap, RS-232 / RS-485) of COM1 from CODESYS, and, if it
turns out to be possible (see D), those of the 750-652.

Work **strictly additively**: a folder `30 MQTT Serial` with new POUs, DUTs
and a GVL, and one call in an existing task. Do not delete or rename existing
objects. **Build** the application to check it, but do **not** download it,
go online or change the device tree without asking me first.

## Setup (fixed, do not change)

| | |
|---|---|
| Controller | WAGO PFC200 750-8212, firmware 04.09.01(31), 192.168.1.17, single core, armv7 |
| CODESYS | runs in a Docker container (`cds3`) **without KBUS** (`KBUS=false`) |
| KBUS and COM1 owner | the program `kbus-gateway` (container); it publishes both on MQTT |
| Broker | `127.0.0.1:1883` on the controller, no login, MQTT 3.1.1, QoS 0, topic prefix `kbus` |
| MQTT from CODESYS | the project uses `WagoAppCloud`; **Connection 1** of *Cloud Connectivity* points to `127.0.0.1:1883` (Native MQTT, client ID `CODESYS`). Use Connection 1. |
| Node | 1 = 8DI, 2 = 8DO, **3 = 750-652** (process image 48 bytes in / 48 bytes out) |
| Wiring (tested) | COM1 (RS-485) is wired to the 750-652 (RS-485, A–A, B–B). Both run at **19200 baud, 8N1**. Bytes sent on one side arrive on the other: tested in both directions |

Because CODESYS runs without KBUS, the project must **not** contain a KBus in
its device tree. If it still has one, tell me and propose how to remove it;
don't remove it yourself.

## Before writing code: look first, then report, then wait for my OK

1. **MQTT library.** Read the real interfaces of `FbPublishMQTT_2`,
   `FbSubscribeMQTT_2` (and how binary payloads are passed: pointer + size)
   in the library manager. Binary payloads are essential here (serial bytes).
2. **WAGO serial libraries.** Find the standard WAGO libraries and function
   blocks the project has or can add for:
   - a serial port of the controller (COM1), e.g. in `WagoAppCom` or
     `WagoAppSerial`;
   - the **750-652**: the function block that drives it through its process
     image (it takes the module's input and output bytes, or an I/O
     structure). List names, versions, inputs/outputs, and **how it expects
     the process image** (array of bytes, a typed structure, 8/24/48 bytes).
   - whether that 750-652 function block can **set the module's serial
     parameters** (baud rate, format, RS-232/RS-485) itself, and how: through
     the process image, through register access, or not at all.
3. **JSON.** Only needed for COM1 settings (plain payloads, see A). If a JSON
   library is not available, no JSON parser is needed.
4. Report what you found in a few lines, with your plan for A–D, and wait for
   my OK.

## A. COM1 (owned by the gateway)

The gateway owns `/dev/serial` and forwards it **transparently**; CODESYS
cannot open COM1 itself. A standard WAGO COM-port function block can
therefore **not** be used on COM1. Write `FB_MqttCom1` with an interface
**modelled on the standard WAGO serial function block** you found (same input
and output names and meaning where possible: send request, data, length,
received data, received length, busy/done/error), on these topics:

| Direction | Topic | Payload |
|---|---|---|
| send | publish `kbus/serial/com1/tx/set` (no retain) | **binary**, 1–512 bytes, sent as they are |
| receive | subscribe `kbus/serial/com1/rx` | **binary**, **one message per received frame** (a pause of `framegap` ms ends a frame) |
| state | subscribe `kbus/serial/com1/open` (retained) | `true` / `false` |
| current settings | subscribe `kbus/serial/com1/mode`, `baudrate`, `format`, `framegap` (retained) | `rs485`, `19200`, `8N1`, `10` |
| what this controller supports | subscribe `kbus/serial/com1/options`, `modes` (retained) | `{"baudrates":[300,…,921600],"databits":[5,6,7,8],"parity":["N","E","O"],"stopbits":[1,2],"framegap":[1,1000]}`, `["rs232","rs485"]` |
| change settings | publish `kbus/serial/com1/mode/set`, `baudrate/set`, `format/set`, `framegap/set` (no retain) | `rs485`, `19200`, `8N1`, `10` (plain text) |
| statistics | subscribe `kbus/serial/com1/statistics` | `{"txBytes":..,"rxBytes":..,"frames":..,"dropped":..,"errors":..}` |
| rejected command | subscribe `kbus/error` | `{"topic":"kbus/serial/com1/…","error":"…"}` |

- Settings inputs of `FB_MqttCom1`: `eMode`, `udiBaudrate`, `sFormat`,
  `uiFrameGap`. Publish a `…/set` **only when the input differs from the
  retained current value**, never cyclically. The gateway stores them (they
  survive a restart) and refuses values this controller does not support
  (answer on `kbus/error`: show it as an error output of the FB).
- Outputs: the current settings, `xOpen`, the statistics, `xError` /
  `sError`.

## B. 750-652: data with the standard WAGO function block

The 750-652 has no driver in the gateway; its **48-byte process image** is
passed through MQTT unchanged:

| Direction | Topic | Payload |
|---|---|---|
| module → CODESYS | subscribe `kbus/module/3/in` | **48 bytes binary**, the module's input image (S0, S1, D0..D45), retained, on change, at most every 100 ms |
| CODESYS → module | publish `kbus/module/3/out/set` (no retain) | **exactly 48 bytes binary**, the module's output image (C0, C1, D0..D45) |

Write `FB_MqttIoBridge652` that copies the received 48 bytes into the input
structure the standard WAGO 750-652 function block expects, and publishes the
FB's 48 output bytes **only when they change**. Then use the WAGO FB for the
750-652 as on a normal KBUS ("virtual I/O").

Reference (WAGO 750-652 manual v1.4.0, pages 29–32, 52–54), for checking
only, the WAGO FB does this itself: S0 bit 0 TA, bit 1 RR, bit 2 IA, bits
3–5 input length 0–2, bit 6 BUF_F; S1 bits 0–2 input length 3–5, bit 3
BUF_E, bit 5/6/7 parity/framing/overrun error; C0 bit 0 TR, bit 1 RA, bit 2
IR, bit 3 SC, bits 4–6 output length 0–2; C1 bits 0–2 output length 3–5.
Init: IR = 1 until IA = 1, then IR = 0. Send: data + length, invert TR, wait
TA = TR. Receive: when RR ≠ RA, read the length and data, invert RA.

Write a short comment in the FB: every handshake step takes one MQTT round
trip (about 20–120 ms on this controller) instead of one KBUS cycle. Bytes
are still transferred correctly; the throughput is lower.

## C. Test (build only, I download and test myself)

Write a small test program `prgSerialTest` (disabled by default with
`xEnable := FALSE`): when enabled, it sends `HELLO` on COM1 and expects it on
the 750-652, and sends `WAGO652` on the 750-652 and expects it on COM1;
outputs `xCom1To652Ok`, `x652ToCom1Ok`, the received bytes and an error text.

## D. 750-652 settings from CODESYS: find out first, do not build yet

I want to change the 750-652's serial settings (baud rate, format,
RS-232/RS-485) from CODESYS, through MQTT to the module. Facts:

- The 750-652 has **no mailbox** in its process image (the manual's process
  image has only C0/C1, S0/S1 and data bytes).
- Its settings are stored in **registers** of the module (register
  communication, table 0). The gateway can **read** them
  (`kbus/module/3/reg/get` = `{"table":0,"register":32,"id":"x"}`, answer on
  `kbus/module/3/reg/value`); registers 32–36 currently hold `0x4056`,
  `0x0030`, `0x0008`, `0x001E`, `0x001E` for 19200 8N1, RS-485, 48-byte
  image. The gateway can **not write** registers (deliberately, it changes
  the module's EEPROM). The module manual does not document the register
  bits.

So: find out in the WAGO libraries and their documentation (library
manager, the function block documentation, any register descriptions)
whether and how the 750-652's settings can be changed: through its process
image, through a WAGO function block for register access, or not at all.
**Report what you find, with the source**, and do not build it. If register
writing is the only way, list the registers and bit meanings you found, so
that the gateway can get a restricted write function for exactly these.

## Rules

- Never publish `…/set` topics with the retain flag.
- Publish only on change or on an explicit request, never every task cycle.
- Binary payloads: pass them as bytes (pointer + size), not as strings.
- Short comments in English.
- At the end: the build result (errors/warnings), the new objects, how to use
  `FB_MqttCom1` and `FB_MqttIoBridge652`, your findings for D with sources,
  and what I still have to do (device tree, download, test). Download
  nothing yourself.
