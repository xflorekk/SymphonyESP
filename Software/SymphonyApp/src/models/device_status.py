from dataclasses import dataclass, field

from .enums import AudioSource, PlayState, BtConnState
from .audio_format import AudioFormat
from .tcp_stream_status import TcpStreamStatus
from .net_radio_status import NetRadioStatus


@dataclass
class BtStatus:
    conn_state: BtConnState = BtConnState.DISCONNECTED
    audio_state: PlayState = PlayState.IDLE
    vol_per: int = 0
    vol_abs: int = 0
    audio_format: AudioFormat = field(default_factory=AudioFormat)
    title: str = ""
    artist: str = ""
    meta_mask: int = 0


@dataclass
class DeviceStatus:
    net_up: bool = False
    active_src: AudioSource = AudioSource.NONE
    play_state: PlayState = PlayState.IDLE
    volume: int = 0

    audio_format: AudioFormat = field(default_factory=AudioFormat)
    title: str = ""
    artist: str = ""
    meta_mask: int = 0

    tcp_stream: TcpStreamStatus = field(default_factory=TcpStreamStatus)
    net_radio: NetRadioStatus = field(default_factory=NetRadioStatus)
    bt: BtStatus = field(default_factory=BtStatus)

    def is_playing(self) -> bool:
        return self.play_state == PlayState.RUNNING

    def is_paused(self) -> bool:
        return self.play_state == PlayState.PAUSED
