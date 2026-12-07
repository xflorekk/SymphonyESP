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

        req_id = payload.get(
            "id",
            payload.get("req_id")
        )

        status = payload.get("status")
        raw_type = payload.get("type")

        data = payload.get("data", payload)

        if not isinstance(data, dict):
            data = payload

        # Event message
        if "evt" in payload:
            response_type = ResponseType.EVENT

        # Error response
        elif status in ("err", "error"):
            response_type = ResponseType.ERROR

        # Device status response
        elif (
            raw_type == "status"
            or "app_state" in data
        ):
            response_type = ResponseType.STATUS

        # Diagnostics response
        elif (
            raw_type == "diag"
            or "cmd_cnt" in data
            or "err_cnt" in data
            or "evt_cnt" in data
        ):
            response_type = ResponseType.DIAG

        # Command acknowledgement
        elif status == "ok" or raw_type == "ack":
            response_type = ResponseType.ACK

        # Alternative response format
        elif raw_type == "event":
            response_type = ResponseType.EVENT

        elif raw_type == "error":
            response_type = ResponseType.ERROR

        else:
            response_type = ResponseType.UNKNOWN

        return cls(
            response_type=response_type,
            req_id=req_id,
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

    def is_event(self) -> bool:
        return self.response_type == ResponseType.EVENT

    def get_error_message(self) -> str | None:

        if not self.is_error():
            return None

        return self.data.get("msg", "Unknown error")

    def get_event_name(self) -> str | None:

        if not self.is_event():
            return None

        return self.data.get("evt")