from datetime import datetime
from ipaddress import IPv4Address

from .device_status import DeviceStatus


class Device:
    def __init__(
        self,
        device_id: str,
        name: str,
        ip_address: str,
        port: int
    ):
        self.device_id = device_id
        self.name = name

        self.set_ip_address(ip_address)
        self.set_port(port)

        self.is_connected = False
        self.last_seen = datetime.now()

        self.status: DeviceStatus | None = None

    def set_ip_address(self, ip_address: str) -> None:
        self.ip_address = str(IPv4Address(ip_address))

    def set_port(self, port: int) -> None:
        if not 1 <= port <= 65535:
            raise ValueError("Invalid port")

        self.port = port

    def get_endpoint(self) -> tuple[str, int]:
        return self.ip_address, self.port

    def update_last_seen(self) -> None:
        self.last_seen = datetime.now()

    def update_status(self, status: DeviceStatus) -> None:
        self.status = status

    def set_connected(self, connected: bool) -> None:
        self.is_connected = connected

    def __str__(self) -> str:
        return (
            f"{self.name} "
            f"({self.ip_address}:{self.port})"
        )

    def __eq__(self, other: object) -> bool:
        if not isinstance(other, Device):
            return NotImplemented

        return self.device_id == other.device_id