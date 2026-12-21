from dataclasses import dataclass

from .enums import Codec


@dataclass
class NetRadioStatus:
    configured: bool = False
    url: str = ""
    codec: Codec = Codec.NONE
