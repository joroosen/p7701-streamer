# AXIS P7701 streamer

A small program that plays one RTSP camera on an AXIS P7701 video decoder. It runs beside the stock firmware. Nothing is flashed, and the bootloader is not changed.

Keep the decoder on a private network. The installer turns Telnet on so it can copy the program.

## Use

1. On the Axis web page, open System Options, then Maintenance, and restore the factory default. The decoder restarts as a stock unit.
2. On this PC, double-click `scripts/p7701-install.cmd`.
3. In the window, type the decoder address, the Axis account, and the Axis password. Those values stay in the window. They are not written into this project.
4. Click Install. The first run turns on Telnet, copies the program, and starts the page. The decoder may restart.
5. Open `http://<decoder>:8080/`. The first visit asks you to choose a password for this page. Use at least 8 characters. This password is only for the page, not for the Axis login.
6. Add a camera, pick it, and press Start.

To update the program on a decoder that already has it, run `scripts/p7701-install.cmd` again. The cameras and the page password stay on the decoder.

## What works

The picture is on the DVI output. In the Axis page, leave Video output on VGA and DVI. The yellow RCA plug does not show this picture at the same time.

The stream must be H.264 Baseline, without CABAC, around 640 by 480. One camera plays at a time.

## What does not work yet

Sound does not work. The 3.5 mm socket stays quiet. Leave **Play sound from the 3.5 mm output** off. Turning it on can turn the picture green.

Other limits:

- Main and High profiles, and a high-resolution clear stream, do not play.
- Fullscreen works on the first start after a restart. Starting that picture again in the same session freezes it. The page then asks for a reboot.
- A green or frozen picture is cleared with the hardware power switch. A restart from the page does not always recover it.
- The 4-pin connector has one button input. This program does not read that button yet.

## Build

From WSL, in this project:

```sh
bash scripts/build-playerd.sh
```

The toolchain stays in the WSL home directory `~/p7701-firmware-build`. The program is written to `dist/playerd`. Installing that file is what `scripts/p7701-install.cmd` does. You do not need to copy it by hand.

This folder does not contain a decoder address, a camera address, or a password.
