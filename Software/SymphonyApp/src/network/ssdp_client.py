import socket
import time

from urllib.parse import urlparse

from ..models.device import Device


class SSDPClient:
    SSDP_ADDRESS = "239.255.255.250"
    SSDP_PORT = 1900

    def __init__(
        self,
        control_port: int,
        timeout: float = 3.0,
        search_target: str = "ssdp:all"
    ):
        self.control_port = control_port
        self.timeout = timeout
        self.search_target = search_target

    def build_request(self) -> bytes:
        message = (
            "M-SEARCH * HTTP/1.1\r\n"
            f"HOST: {self.SSDP_ADDRESS}:{self.SSDP_PORT}\r\n"
            'MAN: "ssdp:discover"\r\n'
            "MX: 2\r\n"
            f"ST: {self.search_target}\r\n"
            "\r\n"
        )

        return message.encode("utf-8")

    def discover(self) -> list[Device]:
        devices: dict[str, Device] = {}

        with socket.socket(
            socket.AF_INET,
            socket.SOCK_DGRAM,
            socket.IPPROTO_UDP
        ) as sock:

            sock.setsockopt(
                socket.IPPROTO_IP,
                socket.IP_MULTICAST_TTL,
                2
            )

            sock.sendto(
                self.build_request(),
                (
                    self.SSDP_ADDRESS,
                    self.SSDP_PORT
                )
            )

            deadline = time.monotonic() + self.timeout

            while time.monotonic() < deadline:
                remaining = deadline - time.monotonic()

                if remaining <= 0:
                    break

                sock.settimeout(remaining)

                try:
                    data, address = sock.recvfrom(4096)

                    device = self.parse_response(
                        data.decode(
                            "utf-8",
                            errors="replace"
                        ),
                        address[0]
                    )

                    if device is not None:
                        devices[device.device_id] = device

                except socket.timeout:
                    break

                except ValueError:
                    continue

        return list(devices.values())

    def parse_response(
        self,
        response: str,
        source_ip: str
    ) -> Device | None:

        lines = response.splitlines()

        if not lines:
            return None

        if not lines[0].startswith("HTTP/1.1 200"):
            return None

        headers: dict[str, str] = {}

        for line in lines[1:]:
            if ":" in line:
                key, value = line.split(":", 1)

                headers[key.strip().lower()] = (
                    value.strip()
                )

        target = headers.get("st", "")
        usn = headers.get("usn", "")
        server = headers.get("server", "")
        location = headers.get("location", "")

        # Temporary Symphony identification
        identity = f"{target} {usn} {server} {location}"

        if "symphony" not in identity.lower():
            return None

        device_id = (
            usn.split("::", 1)[0]
            if usn
            else source_ip
        )

        name = headers.get(
            "x-device-name",
            "Symphony"
        )

        parsed_location = urlparse(location)

        ip_address = (
            parsed_location.hostname or source_ip
        )

        port = int(
            headers.get(
                "x-control-port",
                self.control_port
            )
        )

        return Device(
            device_id=device_id,
            name=name,
            ip_address=ip_address,
            port=port
        )