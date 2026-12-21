import json

from enum import Enum
from dataclasses import dataclass, field
from typing import Any

from ..models.enums import AudioSource, PlayState, BtConnState, Codec
from ..models.device_status import DeviceStatus, BtStatus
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

        req_id = payload.get("id")
        status = payload.get("status")
        data = payload.get("data", payload)

        if not isinstance(data, dict):
            data = payload

        if "evt" in payload:
            response_type = ResponseType.EVENT

        elif status == "err":
            response_type = ResponseType.ERROR

        elif (
            status == "ok"
            and "active_src" in data
            and "play_state" in data
            and "vol" in data
        ):
            response_type = ResponseType.STATUS

        elif (
            status == "ok"
            and any(
                key in data
                for key in ("cmd_cnt", "evt_cnt", "err_cnt")
            )
        ):
            response_type = ResponseType.DIAG

        elif status == "ok":
            response_type = ResponseType.ACK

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

        server = self.data["server"]
        radio = self.data["radio"]
        audio_format = self.data["fmt"]
        meta = self.data.get("meta", {})
        bt = self.data.get("bt", {})
        bt_fmt = bt.get("fmt", {})
        bt_meta = bt.get("meta", {})

        return DeviceStatus(
            net_up=bool(self.data.get("net_up", False)),
            active_src=self._parse_enum(AudioSource, self.data["active_src"]),
            play_state=self._parse_enum(PlayState, self.data["play_state"]),
            volume=int(self.data["vol"]),
            audio_format=AudioFormat(
                sample_rate=int(audio_format["rate"]),
                channels=int(audio_format["ch"]),
                bits=int(audio_format["bits"]),
            ),
            title=str(meta.get("title", "")),
            artist=str(meta.get("artist", "")),
            meta_mask=int(meta.get("mask", 0)),
            tcp_stream=TcpStreamStatus(
                configured=bool(server["configured"]),
                host=str(server["host"]),
                port=int(server["port"]),
                codec=self._parse_enum(Codec, server["codec"]),
            ),
            net_radio=NetRadioStatus(
                configured=bool(radio["configured"]),
                url=str(radio["url"]),
                codec=self._parse_enum(Codec, radio["codec"]),
            ),
            bt=BtStatus(
                conn_state=self._parse_enum(
                    BtConnState, bt.get("conn", "disconnected")
                ),
                audio_state=self._parse_enum(
                    PlayState, bt.get("audio_state", "idle")
                ),
                vol_per=int(bt.get("vol_per", 0)),
                vol_abs=int(bt.get("vol_abs", 0)),
                audio_format=AudioFormat(
                    sample_rate=int(bt_fmt.get("rate", 0)),
                    channels=int(bt_fmt.get("ch", 0)),
                    bits=int(bt_fmt.get("bits", 0)),
                ),
                title=str(bt_meta.get("title", "")),
                artist=str(bt_meta.get("artist", "")),
                meta_mask=int(bt_meta.get("mask", 0)),
            ),
        )

    def is_success(self) -> bool:
        return self.response_type in (
            ResponseType.ACK,
            ResponseType.STATUS,
            ResponseType.DIAG
        )

    def is_error(self) -> bool:
        return self.response_type == ResponseType.ERROR

    def is_event(self) -> bool:
        return self.response_type == ResponseType.EVENT

    def get_error_message(self) -> str | None:
        if not self.is_error():
            return None

        code = self.data.get("code")
        msg = self.data.get("msg", "Unknown error")
        detail = self.data.get("detail")

        text = f"[{code}] {msg}" if code is not None else str(msg)
        if detail:
            text = f"{text} ({detail})"
        return text

    def get_event_name(self) -> str | None:
        if not self.is_event():
            return None

        return self.data.get("evt")
