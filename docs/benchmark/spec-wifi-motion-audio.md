
# B2: Wi-Fi motion and audio node

Design this board from an empty folder to manufacturing files.

- **Board:** 4 layers, 1.6 mm, rectangle 70 x 50 mm, an M3 mounting hole in each corner (centre 4 mm from both edges). One inner layer is an unbroken GND plane without tracks.
- **Input:** USB-C receptacle (USB 2.0, 16 pins), 5 V, used for power and data. CC resistors for a 5 V sink, a resettable fuse, ESD protection on D+ / D-, bulk capacitor.
- **3.3 V supply:** a synchronous buck converter in SOT-23-5 (TLV62569 or equivalent), at least 1 A, with the parts its datasheet asks for.
- **MCU:** ESP32-S3-WROOM-1 module (a version without octal PSRAM). Decoupling at its supply pin, RC on EN, a reset button and a boot button. Its native USB goes to the USB-C receptacle.
- **microSD:** a push-push socket on SPI, with pull-ups on the lines that need them and its own decoupling.
- **Audio:** an I2S class-D amplifier (MAX98357A in TQFN-16 or equivalent) supplied from 5 V, with the capacitors its datasheet asks for, and a 2-pin JST PH connector for an 8 ohm speaker.
- **Motion:** a 3-axis I2C accelerometer (LIS3DH or equivalent), one interrupt line to the MCU.
- **I2C connector:** a 4-pin JST SH 1.0 mm connector (GND, 3V3, SDA, SCL) on the same bus; one pair of pull-ups.
- **Other:** a power LED, a status LED and a user button on MCU pins, a 6-pin 2.54 mm header with 3V3, GND, UART0 TX and RX and two free GPIOs.
- **Placement:** USB-C, microSD, speaker and I2C connectors at board edges, opening outwards. The antenna end of the module at a board edge, with no copper on any layer under the antenna. The buck converter's input capacitor, IC and inductor close together. Each decoupling capacitor next to the pin it serves.
- **Routing:** the 5 V and 3.3 V supply paths and both speaker lines at least 0.5 mm wide (or a pour), narrower only to enter a pad. D+ and D- side by side from the receptacle to the module. GND pour on both outer layers. Nothing left unrouted.
- **Parts:** real, orderable parts with the manufacturer part number in the schematic. Symbols and footprints from whatever source your tools offer.
- **Deliver, in the project folder:** saved schematic and board, ERC and DRC with 0 errors (explain what is left), Gerbers and drill, BOM, pick-and-place file.

Work on your own to the end; nobody will answer questions. Use the EDA tools you have for all changes to the design. Finish with a summary of at most 10 lines: what was made, the ERC / DRC / unrouted counts, and what does not meet the spec.
