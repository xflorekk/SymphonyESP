from dataclasses import dataclass

from .enums import Codec


@dataclass
class TcpStreamStatus:
    configured: bool = False
    host: str = ""
    port: int = 0
    codec: Codec = Codec.NONE
