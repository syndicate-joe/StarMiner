## Flashing Factory Image
You can flash [factory images](https://github.com/bitaxeorg/ESP-Miner/releases) to your Bitaxe using generic ESP32 flashing tools such as the [esptool-js website](https://espressif.github.io/esptool-js/)

- Power up your bitaxe via the barrel connector
- attach your bitaxe USB to your computer
- open of the [esptool-js website](https://espressif.github.io/esptool-js/) in Chrome
- Under the `Program` heading set the baudrate to 921600 (this should be the default)
- click Connect
- Chrome will popup a window asking you which serial port you weant to connect to. 
    - on Mac and Linux the correct serial port will have something similar to `usbmodem1434401` in the name
    - on PC it will prolly be one of those COM ports. Good luck.
- Select the proper serial port and then click connect
- Once the ESP Tool has connected to your Bitaxe over serial, Set the Flash Address to `0x0`
- Under File click "Choose File" and select the [factory image](https://github.com/bitaxeorg/ESP-Miner/releases) you want to flash. it's called something like `esp-miner-factory-400-v2.1.5.bin` Be sure to use the image with the same version number as your Bitaxe (400 in this case)
- Down below click the "Program" button
- Wait paitiently.
- Keep waiting until the console on ESP Tool says "Leaving..."
- If you are _sure_ you have seen ESP Tool say "Leaving..." then you're bitaxe might restart.
- If you bitaxe hasn't restarted, you can press the RESET button on the bitaxe
- The self-test should run. this can take a second. You'll need to press the RESET button on the bitaxe once the self-test has passed.

## Batch flasher

`tools/flash_esp32s3_firmware.py` continuously scans `/dev/tty.usbmodem*` and flashes all detected ESP32-S3 devices concurrently.

```bash
# Complete merged/factory image: written at 0x0.
python3 tools/flash_esp32s3_firmware.py firmware/release/factory/601a.factory.release.<version>.bin

# OTA app image: explicitly selected and installed as the factory app.
python3 tools/flash_esp32s3_firmware.py --ota firmware/release/factory/ota/esp-miner.bin
```

For an OTA app image, the script writes the app to `factory@0x10000` and then erases only `otadata@0xf10000` so the new factory app boots reliably. NVS settings and the existing `www` partition are preserved; use the separate `.www` upgrade path when the Web UI must also be updated.
