# Halcyon

**A Minimal, Low-Power Hi-Fi Walkman**

Halcyon is an open-source, wired-only, physical-button digital audio player in a Walkman form factor. Inspired by the Persona 3 Walkman and its real-life equivalent, the Sony NW-S203F.

Halcyon is available on GitHub under the <a href="https://github.com/Shim06/Halcyon/blob/main/LICENSE" target="_blank">GNU General Public License v3.0 (GPLv3)</a>.

> **Status: early development.** Firmware has moved to the STM32U575 and is being prototyped on a 48-pin dev board. The custom board's schematic is mostly complete; PCB layout and the enclosure are next.

## Design Philosophy

Halcyon is designed to be a minimalist, low-power, high-quality digital audio player recreating the classic retro digital audio player design. No wireless, no touchscreen, no apps, no streaming. Your entire library lives on a microSD card. It is a pocketable, portable, and easy-to-use device operated with physical buttons, designed to last several hours on a single charge.

## Hardware

Target design for the custom board. The KiCad project is in [`hardware/`](hardware/).

| Block | Part |
|---|---|
| MCU | STM32U575RGT6 (LQFP64) |
| DAC + headphone amp | CS43131, with a 22.5792 MHz crystal |
| Headphone jack | PJ-393 |
| Level shifting | TXS0102, SN74LVC1T45 |
| Charger | BQ24232 |
| Power | TPS63000 (3.3V); TPS62A0569 (2.1V) feeding three TPS7A2018 (1.8V) |
| Display | Winstar WED0244, 0.91" 128×32 monochrome OLED, SPI |
| Storage | microSD, 4-bit SDIO, FAT32/exFAT |
| USB | USB-C with USBLC6-2 ESD protection |
| PCB | 4-layer, Top (Signal) / GND / PWR / Bottom (Signal) |

The battery cell has not been selected yet.

## Firmware

The firmware is bare-metal C: an interrupt-driven superloop that waits for interrupts (`WFI`) between work. The audio path is driven by DMA. The player will support WAV, FLAC, and MP3 playback at up to 32-bit/192 kHz; only WAV is implemented so far.

### Playback pipeline

```
Target:     microSD --FatFs/SDIO--> decoder (WAV/FLAC/MP3) --> PCM buffer --SAI/DMA--> CS43131 --> headphones
Prototype:  microSD --FatFs/SPI---> WAV parser ------------> PCM buffer --SAI/DMA--> I2S output
```

The DMA runs in circular mode over a double buffer. When it finishes half the buffer, a HAL callback flags that half as empty. The superloop then refills it from the SD card.

The prototype plays 16, 24, and 32-bit stereo WAV and reconfigures the SAI clock for the 44.1 kHz and 48 kHz sample rate families. The MCU is currently the I2S clock master; the custom board is planned to make the CS43131 the master.

### Library indexing

FatFs opens files by path, not by number. There is no "open track 4,217". Holding the whole library in RAM caps how big a library you can support. So the firmware scans the card once and writes index files under `.Halcyon/` that map a plain integer to a file:

- `track_indexer.c` writes `.idx` files for browsing by file, artist, album, and genre, both per folder and across the whole card.
- `navigation.c` writes `navigation.idx`, a table used to locate the right index for a mode, folder, and group.
- Any entry is read by position with a seek, so tracks are not all held in RAM during playback.

## Status

| Area | State |
|---|---|
| Port to STM32U575 | Done on a 48-pin prototype board |
| SD card (FatFs over SPI with DMA) | Implemented on prototype; 4-bit SDIO not yet |
| WAV DMA playback | Prototype; fixed volume |
| Library indexing and navigation | Written, untested; index build disabled at startup, staleness check is a stub |
| Player controls (modes, folders, groups) | Written, not wired up to buttons |
| Audio metadata parsing | Artist from WAV filename only; no tag parsing |
| FLAC / MP3 decode | Not implemented |
| Display / UI | LVGL initialized; no display driver |
| CS43131 driver | Not implemented |
| Schematic | Mostly complete |
| PCB layout | Not routed |
| Enclosure | Not designed |

## Roadmap

1. PCB layout
2. CS43131 bring-up over I2C
3. 4-bit SDIO storage on the custom board
4. Display driver, UI, and button controls
5. Audio metadata parsing
6. FLAC and MP3 decoding
7. `AudioSource` abstraction (WAV/FLAC/MP3) once all decoders are implemented
8. Enclosure design
9. USB DAC mode

## Building

The current firmware is for the prototype setup, not the custom board.

1. Import the repository into STM32CubeIDE as an existing project (configured for STM32U575CIU6).
2. Wire a microSD module to SPI2: CS `PB12`, SCK `PB13`, MISO `PB14`, MOSI `PB15`.
3. Wire an I2S DAC to SAI1: BCK `PA8`, LRCK `PA9`, DOUT `PA10`.
4. The test track path is hardcoded in `Core/Src/main.c`. Put a stereo WAV at that path or change it.
5. Build and flash over SWD with an ST-LINK. Debug output goes to SWO.

## Contributing

Pull requests are welcome. For major changes, please open an issue first
to discuss what you would like to change.

## License

This project is licensed under the GNU General Public License v3.0 (GPLv3) - see the [LICENSE](LICENSE) file for more details.