import struct

from dataclasses import dataclass


REQ_MAGIC = 0x4743484B
RESP_MAGIC = 0x4443484B
RESP_ERR_LEN = 0xFFFFFFFF

REQ_HEADER_SIZE = 12
RESP_HEADER_SIZE = 8

MIN_CHUNK_SIZE = 1024
DEFAULT_CHUNK_SIZE = 16 * 1024
MAX_CHUNK_SIZE = 64 * 1024


@dataclass(frozen=True)
class AudioRequest:

    offset: int
    length: int

    @classmethod
    def from_bytes(cls, data: bytes) -> "AudioRequest":

        if len(data) != REQ_HEADER_SIZE:
            raise ValueError("Invalid request header size")

        magic, offset, length = struct.unpack(
            "!III", data
        )

        if magic != REQ_MAGIC:
            raise ValueError("Invalid GCHK magic")

        return cls(
            offset=offset,
            length=length
        )

    def is_bye(self) -> bool:
        return self.length == 0


class AudioResponse:

    @staticmethod
    def build_chunk(data: bytes) -> bytes:

        if len(data) > MAX_CHUNK_SIZE:
            raise ValueError("Audio chunk too large")

        header = struct.pack(
            "!II",
            RESP_MAGIC,
            len(data)
        )

        return header + data

    @staticmethod
    def build_eof() -> bytes:

        return struct.pack(
            "!II",
            RESP_MAGIC,
            0
        )

    @staticmethod
    def build_error() -> bytes:

        return struct.pack(
            "!II",
            RESP_MAGIC,
            RESP_ERR_LEN
        )