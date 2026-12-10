import socket
import threading

from collections.abc import Callable

from ..models.device import Device
from ..protocol.command import Command
from ..protocol.response import Response


class TCPClient:
    MAX_MESSAGE_SIZE = 65536

    def __init__(
        self,
        device: Device,
        timeout: float = 3.0
    ):
        self.device = device
        self.timeout = timeout

        self._socket: socket.socket | None = None
        self._receive_thread: threading.Thread | None = None

        self._running = False
        self._send_lock = threading.Lock()
        self._request_lock = threading.Lock()

        self._request_id = 0

        self.on_response: Callable[[Response], None] | None = None
        self.on_error: Callable[[Exception], None] | None = None
        self.on_disconnect: Callable[[], None] | None = None

    def connect(self) -> None:
        if self._running:
            return

        sock = socket.create_connection(
            self.device.get_endpoint(),
            timeout=self.timeout
        )

        sock.settimeout(1.0)

        self._socket = sock
        self._running = True

        self.device.set_connected(True)

        self._receive_thread = threading.Thread(
            target=self._receive_loop,
            args=(sock,),
            daemon=True
        )

        self._receive_thread.start()

    def disconnect(self) -> None:
        self._running = False

        sock = self._socket
        self._socket = None

        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

            sock.close()

        thread = self._receive_thread

        if (
            thread is not None
            and thread is not threading.current_thread()
        ):
            thread.join(timeout=2.0)

        self._receive_thread = None
        self.device.set_connected(False)

    def is_connected(self) -> bool:
        return self._running and self._socket is not None

    def next_request_id(self) -> int:
        with self._request_lock:
            self._request_id = (
                self._request_id % 0xFFFFFFFF
            ) + 1

            return self._request_id

    def send_command(self, command: Command) -> None:
        with self._send_lock:
            sock = self._socket

            if not self._running or sock is None:
                raise ConnectionError(
                    "Device is not connected"
                )

            sock.sendall(command.to_bytes())

    def _receive_loop(
        self,
        sock: socket.socket
    ) -> None:

        buffer = bytearray()

        try:
            while self._running:

                try:
                    chunk = sock.recv(4096)
                except socket.timeout:
                    continue

                if not chunk:
                    break

                buffer.extend(chunk)

                while b"\n" in buffer:
                    line, _, remaining = buffer.partition(
                        b"\n"
                    )

                    buffer = bytearray(remaining)

                    if len(line) > self.MAX_MESSAGE_SIZE:
                        raise ValueError("Message too large")

                    if line.strip():
                        self._handle_message(
                            line.decode("utf-8")
                        )

                if len(buffer) > self.MAX_MESSAGE_SIZE:
                    raise ValueError("Message too large")

        except (OSError, ValueError) as error:
            if self._running and self.on_error:
                self.on_error(error)

        finally:
            sock.close()

            if self._socket is sock:
                self._socket = None
                self._running = False

                self.device.set_connected(False)

                if self.on_disconnect:
                    self.on_disconnect()

    def _handle_message(self, message: str) -> None:
        print(f"RAW RX: {message!r}")

        try:
            response = Response.from_json(message)

            if self.on_response:
                self.on_response(response)

        except (ValueError, KeyError, TypeError) as error:
            if self.on_error:
                self.on_error(
                    ValueError(
                        f"{error} | RAW RX: {message!r}"
                    )
                )