from dataclasses import dataclass

from .enums import Codec


@dataclass
class NetRadioStatus:
    active: bool = False
    url: str = ""
    codec: Codec = Codec.NONE