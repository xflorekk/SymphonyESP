import json

from dataclasses import dataclass, field
from typing import Any

from ..models.enums import CommandId, Codec


COMMAND_NAMES = {
    CommandId.STATUS: "status",
    CommandId.DIAG: "diag",
    CommandId.SET_SRC_NONE: "src_none",
    CommandId.SET_SRC_SERVER: "src_server",
    CommandId.SET_SRC_NET_RADIO: "src_net_radio",
    CommandId.SET_SRC_BT: "src_bt",
    CommandId.SET_SRC_SERVER_CFG: "server_cfg",
    CommandId.SET_SRC_NET_RADIO_CFG: "net_radio_cfg",
    CommandId.SET_SRC_BT_CFG: "bt_cfg",
    CommandId.STOP: "stop",
    CommandId.PAUSE: "pause",
    CommandId.RESUME: "resume",
    CommandId.SET_VOLUME: "set_vol",
    CommandId.SET_META: "set_meta",
}


@dataclass
class Command:
    cmd_id: CommandId
    req_id: int

    args: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict:
        return {
            "id": self.req_id,
            "cmd": COMMAND_NAMES[self.cmd_id],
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

    # ---- Diagnostics & snapshots ----

    @classmethod
    def get_status(cls, req_id: int) -> "Command":
        return cls(CommandId.STATUS, req_id)

    @classmethod
    def get_diag(cls, req_id: int) -> "Command":
        return cls(CommandId.DIAG, req_id)

    # ---- Phase 1: source selection ----

    @classmethod
    def src_none(cls, req_id: int) -> "Command":
        return cls(CommandId.SET_SRC_NONE, req_id)

    @classmethod
    def src_server(cls, req_id: int) -> "Command":
        return cls(CommandId.SET_SRC_SERVER, req_id)

    @classmethod
    def src_net_radio(cls, req_id: int) -> "Command":
        return cls(CommandId.SET_SRC_NET_RADIO, req_id)

    @classmethod
    def src_bt(cls, req_id: int) -> "Command":
        return cls(CommandId.SET_SRC_BT, req_id)

    # ---- Phase 2: source configuration ----

    @classmethod
    def server_cfg(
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

        if codec not in (Codec.MP3, Codec.AAC):
            raise ValueError("Server codec must be MP3 or AAC")

        return cls(
            CommandId.SET_SRC_SERVER_CFG,
            req_id,
            {
                "host": host,
                "port": port,
                "codec": codec.name.lower()
            }
        )

    @classmethod
    def net_radio_cfg(
        cls,
        req_id: int,
        url: str,
        codec: Codec | None = None
    ) -> "Command":
        if (
            not url
            or "\x00" in url
            or len(url.encode("utf-8")) >= 256
        ):
            raise ValueError("Invalid URL length")

        args: dict[str, Any] = {"url": url}
        if codec is not None and codec != Codec.NONE:
            if codec == Codec.PCM:
                raise ValueError("PCM codec is not supported for net radio")
            args["codec"] = codec.name.lower()

        return cls(CommandId.SET_SRC_NET_RADIO_CFG, req_id, args)

    @classmethod
    def bt_cfg(
        cls,
        req_id: int,
        rate: int | None = None,
        ch: int | None = None,
        bits: int | None = None
    ) -> "Command":
        args: dict[str, Any] = {}
        if rate is not None:
            args["rate"] = rate
        if ch is not None:
            args["ch"] = ch
        if bits is not None:
            args["bits"] = bits
        return cls(CommandId.SET_SRC_BT_CFG, req_id, args)

    # ---- Transport and audio control ----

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
    def set_volume(cls, req_id: int, volume: int) -> "Command":
        if not 0 <= volume <= 100:
            raise ValueError("Invalid volume")

        return cls(
            CommandId.SET_VOLUME,
            req_id,
            {"vol": volume}
        )

    @classmethod
    def set_meta(
        cls,
        req_id: int,
        title: str | None = None,
        artist: str | None = None
    ) -> "Command":
        args: dict[str, Any] = {}
        if title is not None:
            args["title"] = title
        if artist is not None:
            args["artist"] = artist
        if not args:
            raise ValueError("At least one of title or artist is required")
        return cls(CommandId.SET_META, req_id, args)
