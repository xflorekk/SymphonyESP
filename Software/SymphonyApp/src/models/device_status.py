from dataclasses import dataclass, field

from .enums import AppState
from .audio_format import AudioFormat
from .tcp_stream_status import TcpStreamStatus
from .net_radio_status import NetRadioStatus


@dataclass
class DeviceStatus:
    app_state: AppState = AppState.INIT

    volume: int = 0

    tcp_stream: TcpStreamStatus = field(
        default_factory=TcpStreamStatus
    )

    net_radio: NetRadioStatus = field(
        default_factory=NetRadioStatus
    )

    audio_format: AudioFormat = field(
        default_factory=AudioFormat
    )

    uptime_ms: int = 0

    def is_playing(self) -> bool:
        return self.app_state == AppState.PLAYING

    def is_paused(self) -> bool:
        return self.app_state == AppState.PAUSED

    def get_uptime_seconds(self) -> float:
        return self.uptime_ms / 1000