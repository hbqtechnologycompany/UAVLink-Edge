"""Minimal SSD1306 128x64 I2C driver using Pillow and smbus2."""

from __future__ import annotations

from typing import Any

from PIL import Image, ImageOps

WIDTH = 128
HEIGHT = 64
DRIVER_ID = "SSD1306 128x64"
_DATA_CHUNK = 32


class SSD1306:
    """SSD1306 monochrome display in page-addressing mode."""

    width = WIDTH
    height = HEIGHT

    def __init__(self, bus: int, address: int, contrast: int = 255) -> None:
        try:
            from smbus2 import SMBus, i2c_msg
        except ImportError as exc:
            raise RuntimeError("Thiếu smbus2; cài gói python3-smbus2") from exc

        self._bus: Any = SMBus(bus)
        self._i2c_msg = i2c_msg
        self.address = int(address)
        self._closed = False

        # Send short command groups; some I2C adapters/panels NACK long command
        # bursts even though they acknowledge individual commands correctly.
        init_commands = (
            (0xAE,),             # display off
            (0xD5, 0x80),        # clock divide
            (0xA8, 0x3F),        # 64 COM rows
            (0xD3, 0x00),        # display offset
            (0x40,),             # start line 0
            (0x8D, 0x14),        # charge pump
            (0x20, 0x02),        # page addressing mode
            (0xA1,),             # segment remap
            (0xC8,),             # COM scan direction
            (0xDA, 0x12),        # COM pin configuration for 128x64
            (0x81, max(0, min(255, int(contrast)))),
            (0xD9, 0xF1),        # pre-charge period
            (0xDB, 0x40),        # VCOMH deselect level
            (0xA4,),             # display follows RAM
            (0xA6,),             # normal (not inverse) display
            (0x2E,),             # stop scrolling
            (0xAF,),             # display on
        )
        for commands in init_commands:
            self._commands(*commands)
        self.clear()

    def _write(self, control: int, payload: bytes | bytearray | list[int]) -> None:
        if self._closed:
            raise OSError("SSD1306 device is closed")
        message = self._i2c_msg.write(self.address, bytes([control]) + bytes(payload))
        self._bus.i2c_rdwr(message)

    def _commands(self, *commands: int) -> None:
        self._write(0x00, [int(command) & 0xFF for command in commands])

    def clear(self) -> None:
        blank = bytes(WIDTH)
        for page in range(HEIGHT // 8):
            self._set_page(page)
            self._write(0x40, blank)

    def _set_page(self, page: int) -> None:
        self._commands(0xB0 | page, 0x00, 0x10)

    def display(self, image: Image.Image) -> None:
        frame = ImageOps.fit(
            image.convert("1"),
            (WIDTH, HEIGHT),
            method=Image.Resampling.NEAREST,
        )
        pixels = frame.load()
        for page in range(HEIGHT // 8):
            data = bytearray(WIDTH)
            row = page * 8
            for x in range(WIDTH):
                value = 0
                for bit in range(8):
                    if pixels[x, row + bit]:
                        value |= 1 << bit
                data[x] = value
            self._set_page(page)
            for start in range(0, WIDTH, _DATA_CHUNK):
                self._write(0x40, data[start : start + _DATA_CHUNK])

    def cleanup(self) -> None:
        if self._closed:
            return
        try:
            self._commands(0xAE)
        except OSError:
            # Do not mask the display error being handled by the caller.
            pass
        finally:
            self._closed = True
            self._bus.close()


def open_display(
    bus: int = 3,
    address: int = 0x3C,
    contrast: int = 255,
    page_mode: bool = False,
) -> SSD1306:
    """Open SSD1306; ``page_mode`` remains accepted for old CLI compatibility."""
    del page_mode
    return SSD1306(bus=bus, address=address, contrast=contrast)


def prepare_image(image: Image.Image, rotate: int = 0) -> Image.Image:
    if rotate:
        image = image.rotate((int(rotate) % 4) * 90, expand=True)
    return ImageOps.fit(
        image.convert("1"),
        (WIDTH, HEIGHT),
        method=Image.Resampling.NEAREST,
    )


def display_image(device: SSD1306, image: Image.Image, rotate: int = 0) -> None:
    device.display(prepare_image(image, rotate=rotate))