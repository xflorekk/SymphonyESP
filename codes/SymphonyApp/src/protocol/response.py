import json

from enum import Enum
from dataclasses import dataclass, field
from typing import Any

from ..models.enums import AppState, Codec
from ..models.device_status import DeviceStatus
from ..models.audio_format import AudioFormat
from ..models.tcp_stream_status import TcpStreamStatus
from ..models.net_radio_status import NetRadioStatus


class ResponseType(Enum):
    ACK = "ack"
    ERROR = "error"
    STATUS = "status"
    EVENT = "event"
    DIAG = "diag"
    UNKNOWN = "unknown"


@dataclass
class Response:
    response_type: ResponseType
    req_id: int | None = None

    data: dict[str, Any] = field(default_factory=dict)

    @classmethod
    def from_json(cls, message: str) -> "Response":
        payload = json.loads(message)

        if not isinstance(payload, dict):
            raise ValueError("Expected a JSON object")

        raw_type = str(
            payload.get("type", "unknown")
        ).lower()

        try:
            response_type = ResponseType(raw_type)
        except ValueError:
            response_type = ResponseType.UNKNOWN

        data = payload.get("data", payload)

        if not isinstance(data, dict):
            raise ValueError("Invalid response data")

        return cls(
            response_type=response_type,
            req_id=payload.get("req_id"),
            data=data
        )

    @staticmethod
    def _parse_enum(enum_class, value):
        if isinstance(value, str):
            return enum_class[value.upper()]

        return enum_class(value)

    def to_device_status(self) -> DeviceStatus:
        if self.response_type != ResponseType.STATUS:
            raise ValueError("Response is not a status")

        tcp = self.data["tcp_stream"]
        radio = self.data["net_radio"]
        audio_format = self.data["format"]
        audio = self.data["audio"]

        return DeviceStatus(
            app_state=self._parse_enum(
                AppState,
                self.data["app_state"]
            ),

            volume=audio["volume"],

            tcp_stream=TcpStreamStatus(
                active=tcp["active"],
                host=tcp["host"],
                port=tcp["port"],
                codec=self._parse_enum(
                    Codec,
                    tcp["codec"]
                )
            ),

            net_radio=NetRadioStatus(
                active=radio["active"],
                url=radio["url"],
                codec=self._parse_enum(
                    Codec,
                    radio["codec"]
                )
            ),

            audio_format=AudioFormat(
                sample_rate=audio_format["sample_rate"],
                channels=audio_format["channels"],
                bits=audio_format["bits"]
            ),

            uptime_ms=self.data["uptime_ms"]
        )

    def is_success(self) -> bool:
        return self.response_type == ResponseType.ACK

    def is_error(self) -> bool:
        return self.response_type == ResponseType.ERROR