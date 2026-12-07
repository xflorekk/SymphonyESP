import json

from dataclasses import dataclass, field
from typing import Any

from ..models.enums import CommandId, Codec


COMMAND_NAMES = {
    CommandId.PLAY_TCP_STREAM: "play_tcp",
    CommandId.PLAY_NET_RADIO: "play_radio",
    CommandId.PLAY_I2S_DIN: "play_i2s",
    CommandId.PLAY: "play",
    CommandId.STOP: "stop",
    CommandId.PAUSE: "pause",
    CommandId.RESUME: "resume",
    CommandId.SET_VOLUME: "set_vol",
    CommandId.GET_STATUS: "status",
    CommandId.GET_DIAG: "diag"
}


@dataclass
class Command:
    cmd_id: CommandId
    req_id: int

    args: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict:
        return {
            "cmd": COMMAND_NAMES[self.cmd_id],
            "id": self.req_id,
            **self.args
        }

    def to_json(self) -> str:
        return json.dumps(
            self.to_dict(),
            ensure_ascii=False,
            separators=(",", ":")
        )

    def to_bytes(self) -> bytes:
        return (self.to_json() + "\n").encode("utf-8")

    @classmethod
    def play_tcp_stream(
        cls,
        req_id: int,
        host: str,
        port: int,
        codec: Codec
    ) -> "Command":

        if (
            not host
            or "\x00" in host
            or len(host.encode("utf-8")) >= 64
        ):
            raise ValueError("Invalid host")

        if not 1 <= port <= 65535:
            raise ValueError("Invalid port")

        return cls(
            CommandId.PLAY_TCP_STREAM,
            req_id,
            {
                "host": host,
                "port": port,
                "codec": codec.name.lower()
            }
        )

    @classmethod
    def play_net_radio(
        cls,
        req_id: int,
        url: str,
        codec: Codec
    ) -> "Command":

        if (
            not url
            or "\x00" in url
            or len(url.encode("utf-8")) >= 256
        ):
            raise ValueError("Invalid URL length")

        return cls(
            CommandId.PLAY_NET_RADIO,
            req_id,
            {
                "url": url,
                "codec": codec.name.lower()
            }
        )

    @classmethod
    def play_i2s_din(cls, req_id: int) -> "Command":
        return cls(CommandId.PLAY_I2S_DIN, req_id)

    @classmethod
    def play(cls, req_id: int) -> "Command":
        return cls(CommandId.PLAY, req_id)

    @classmethod
    def stop(cls, req_id: int) -> "Command":
        return cls(CommandId.STOP, req_id)

    @classmethod
    def pause(cls, req_id: int) -> "Command":
        return cls(CommandId.PAUSE, req_id)

    @classmethod
    def resume(cls, req_id: int) -> "Command":
        return cls(CommandId.RESUME, req_id)

    @classmethod
    def set_volume(
        cls,
        req_id: int,
        volume: int
    ) -> "Command":

        if not 0 <= volume <= 100:
            raise ValueError("Invalid volume")

        return cls(
            CommandId.SET_VOLUME,
            req_id,
            {"val": volume}
        )

    @classmethod
    def get_status(cls, req_id: int) -> "Command":
        return cls(CommandId.GET_STATUS, req_id)

    @classmethod
    def get_diag(cls, req_id: int) -> "Command":
        return cls(CommandId.GET_DIAG, req_id)