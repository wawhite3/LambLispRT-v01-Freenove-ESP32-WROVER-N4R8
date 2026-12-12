# LambLisp OTA Factory Loader (llloader)

The **llloader** is the factory-partition recovery app for OTA-capable ESP32 targets. It lives in
the `factory` slot (0x10000) and streams a new LambLisp VM image into an OTA slot (aux-storage /
network / UART or BLE operator console). A VM that never `mark_valid`s rolls back to factory ->
the loader, so the device stays recoverable.

## Contents
- `src/`                 -- loader source (pure ESP-IDF).
- `platformio.ini`       -- sample PlatformIO project (build/flash at the offsets below).
- `sdkconfig.defaults`, `CMakeLists.txt` -- IDF config.
- `partitions/partitions_4M_ota.csv`    -- shared table (factory @0x10000, ota_0 @0x130000).
- `host/llloader_send.py` -- sends a VM image to the loader over the serial console (below).
- `llloader.bin` (+ bootloader/partitions/ota_data) -- prebuilt classic-ESP32 image, when present.

## Flash (classic-ESP32, 4MB, partitions_4M_ota.csv)
| Offset   | Image                  |
|----------|------------------------|
| 0x1000   | bootloader.bin         |
| 0x8000   | partitions.bin         |
| 0xE000   | ota_data_initial.bin   |
| 0x10000  | llloader.bin (factory) |
| 0x130000 | LambLisp.bin  (ota_0)  |

Build from source: `pio run`.  Flash the factory app: `pio run --target upload` (offset 0x10000).

## Installing a VM image over the serial console
When the loader has no image to boot, or is asked to, it waits in its console rung and prints
`CONSOLE READY`.  Send it an image from a PC with Python 3 and pyserial (`pip install pyserial`):
```
python3 host/llloader_send.py /dev/ttyUSB0 LambLisp.bin      # COM5 etc. on Windows
```
The tool resets the board, waits for `CONSOLE READY`, and sends the image in 4 KB chunks at the
faster rate the loader's banner names; the loader checks each chunk as it arrives and asks again
for a bad one.  The SHA-256 of the whole image is checked before the loader switches to it.

Exit status: 0 installed, 1 refused (digest mismatch), 2 usage or transfer error, 3 no verdict.
For a native-USB board that must not be reset, add `--no-reset --wait-ready`.
