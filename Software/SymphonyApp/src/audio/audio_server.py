import select
import socket
import sys
import threading

from pathlib import Path
from dataclasses import replace
from collections.abc import Callable

from .audio_server_stats import AudioServerStats

from ..protocol.audio_protocol import (
    AudioRequest,
    AudioResponse,
    REQ_HEADER_SIZE,
    MAX_CHUNK_SIZE
)


class AudioServer:

    def __init__(
        self,
        file_path: str,
        host: str,
        port: int = 8000,
        allowed_client_ip: str | None = None
    ):

        self.file_path = Path(file_path)
        self.host = host
        self.port = port
        self.allowed_client_ip = allowed_client_ip

        self._running = threading.Event()
        self._stats_lock = threading.Lock()
        self._socket_lock = threading.Lock()

        self._stats = AudioServerStats()
        self._file_size = 0

        self._server_socket: socket.socket | None = None
        self._client_socket: socket.socket | None = None
        self._pending_client: tuple[socket.socket, tuple[str, int]] | None = None
        self._thread: threading.Thread | None = None

        self.on_log: Callable[[str], None] | None = None

    # ==================================================
    # Server lifecycle
    # ==================================================

    def start(self) -> None:

        if self._running.is_set():
            raise RuntimeError("Audio server already running")

        if self._thread is not None and self._thread.is_alive():
            raise RuntimeError("Previous audio server still stopping")

        if not self.file_path.is_file():
            raise FileNotFoundError(self.file_path)

        if not 1 <= self.port <= 65535:
            raise ValueError("Invalid server port")

        self._file_size = self.file_path.stat().st_size

        if self._file_size == 0:
            raise ValueError("Audio file is empty")

        if self._file_size > 0xFFFFFFFF:
            raise ValueError("Audio file is too large")

        # Verify file access before opening the server.
        with self.file_path.open("rb"):
            pass

        server = socket.socket(
            socket.AF_INET,
            socket.SOCK_STREAM
        )
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)

        try:
            server.bind((self.host, self.port))
            server.listen(4)
            server.settimeout(0.5)
        except OSError:
            server.close()
            raise

        with self._stats_lock:
            self._stats = AudioServerStats()

        with self._socket_lock:
            self._server_socket = server
            self._pending_client = None
            self._running.set()

        self._thread = threading.Thread(
            target=self._server_loop,
            args=(server,),
            daemon=True
        )

        self._thread.start()

        self.log(f"Audio server started: {self.host}:{self.port}")
        self.log(f"Audio file: {self.file_path.name}")
        self.log(f"File size: {self._file_size} bytes")

    def stop(self) -> None:

        self._running.clear()

        with self._socket_lock:
            client = self._client_socket
            server = self._server_socket
            pending = self._pending_client
            self._pending_client = None

        pending_sock = pending[0] if pending is not None else None

        for sock in (client, pending_sock, server):
            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

                try:
                    sock.close()
                except OSError:
                    pass

        thread = self._thread

        if (
            thread is not None
            and thread is not threading.current_thread()
        ):
            thread.join(timeout=2.0)

            if thread.is_alive():
                self.log("Audio server is still stopping")
                return

        with self._socket_lock:
            self._client_socket = None
            self._server_socket = None
            self._pending_client = None

        self._thread = None

        with self._stats_lock:
            self._stats.is_connected = False

        self.log("Audio server stopped")

    def is_running(self) -> bool:

        return self._running.is_set()

    # ==================================================
    # Statistics
    # ==================================================

    def get_file_size(self) -> int:

        return self._file_size

    def get_stats(self) -> AudioServerStats:

        with self._stats_lock:
            return replace(self._stats)

    # ==================================================
    # Server loop
    # ==================================================

    def _server_loop(
        self,
        server: socket.socket
    ) -> None:

        try:
            while self._running.is_set():

                if self._pending_client is not None:
                    client, address = self._pending_client
                    self._pending_client = None
                else:
                    try:
                        client, address = server.accept()
                    except socket.timeout:
                        continue

                with self._socket_lock:
                    if not self._running.is_set():
                        client.close()
                        break

                    self._client_socket = client

                self._configure_client_socket(client)

                try:
                    with client:
                        if (
                            self.allowed_client_ip is not None
                            and address[0] != self.allowed_client_ip
                        ):
                            self.log(f"Rejected audio client: {address[0]}")
                            continue

                        with self._stats_lock:
                            self._stats.is_connected = True
                            self._stats.eof_reached = False
                            self._stats.current_offset = 0

                        self.log(
                            f"Audio client connected: "
                            f"{address[0]}:{address[1]}"
                        )

                        self._handle_client(server, client)

                except OSError as error:
                    if self._running.is_set():
                        with self._stats_lock:
                            self._stats.socket_errors += 1

                        self.log(f"Audio client error: {error}")

                finally:
                    with self._socket_lock:
                        self._client_socket = None

                    with self._stats_lock:
                        self._stats.is_connected = False

                    self.log("Audio client disconnected")

        except OSError as error:
            if self._running.is_set():
                with self._stats_lock:
                    self._stats.socket_errors += 1

                self.log(f"Audio server error: {error}")

        finally:
            if self._pending_client is not None:
                try:
                    self._pending_client[0].close()
                except OSError:
                    pass
                self._pending_client = None

            try:
                server.close()
            except OSError:
                pass

            with self._socket_lock:
                self._server_socket = None
                self._running.clear()

    # ==================================================
    # Audio protocol
    # ==================================================

    def _handle_client(
        self,
        server: socket.socket,
        client: socket.socket
    ) -> None:

        try:
            audio_file = self.file_path.open("rb")
        except OSError as error:
            with self._stats_lock:
                self._stats.file_errors += 1

            self._send_response(client, AudioResponse.build_error())
            self.log(f"File open error: {error}")
            return

        with audio_file:
            while self._running.is_set():

                header = self._recv_exact(
                    server,
                    client,
                    REQ_HEADER_SIZE
                )

                if header is None:
                    return

                try:
                    request = AudioRequest.from_bytes(header)
                except ValueError as error:
                    with self._stats_lock:
                        self._stats.protocol_errors += 1

                    self._send_response(client, AudioResponse.build_error())
                    self.log(f"Protocol error: {error}")
                    return

                if request.is_bye():
                    self.log("Received GCHK BYE")
                    return

                with self._stats_lock:
                    self._stats.chunks_requested += 1

                chunk_size = min(
                    request.length,
                    MAX_CHUNK_SIZE
                )

                try:
                    audio_file.seek(request.offset)
                    data = audio_file.read(chunk_size)
                except OSError as error:
                    with self._stats_lock:
                        self._stats.file_errors += 1

                    self._send_response(client, AudioResponse.build_error())
                    self.log(f"File read error: {error}")
                    return

                # End of stream
                if not data:
                    self._send_response(client, AudioResponse.build_eof())

                    with self._stats_lock:
                        self._stats.chunks_completed += 1
                        self._stats.eof_reached = True
                        self._stats.last_chunk_size = 0
                        self._stats.current_offset = min(
                            request.offset,
                            self._file_size
                        )

                    self.log("End of audio file")
                    continue

                # Send DCHK header and audio payload.
                response = AudioResponse.build_chunk(data)
                self._send_response(client, response)

                with self._stats_lock:
                    self._stats.tx_bytes += len(data)
                    self._stats.chunks_completed += 1
                    self._stats.current_offset = request.offset + len(data)
                    self._stats.last_chunk_size = len(data)
                    self._stats.eof_reached = False

                    if len(data) < request.length:
                        self._stats.short_chunks += 1

    # ==================================================
    # TCP helpers
    # ==================================================

    def _configure_client_socket(self, client: socket.socket) -> None:

        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        client.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)

        if sys.platform == "win32" and hasattr(socket, "SIO_KEEPALIVE_VALS"):
            client.ioctl(socket.SIO_KEEPALIVE_VALS, (1, 5000, 2000))
        else:
            if hasattr(socket, "TCP_KEEPIDLE"):
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 5)
            if hasattr(socket, "TCP_KEEPINTVL"):
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 2)
            if hasattr(socket, "TCP_KEEPCNT"):
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 3)

    def _send_response(self, client: socket.socket, payload: bytes) -> None:

        client.settimeout(5.0)
        try:
            client.sendall(payload)
        finally:
            try:
                client.settimeout(None)
            except OSError:
                pass

    def _try_accept_reconnect(self, server: socket.socket) -> bool:

        try:
            new_client, new_address = server.accept()
        except OSError:
            return False

        if not self._running.is_set():
            try:
                new_client.close()
            except OSError:
                pass
            return True

        if (
            self.allowed_client_ip is not None
            and new_address[0] != self.allowed_client_ip
        ):
            self.log(f"Rejected audio client: {new_address[0]}")
            try:
                new_client.close()
            except OSError:
                pass
            return False

        self._pending_client = (new_client, new_address)
        self.log("Incoming reconnect on server socket, closing previous client")
        return True

    def _recv_exact(
        self,
        server: socket.socket,
        client: socket.socket,
        size: int
    ) -> bytes | None:

        buffer = bytearray()

        while len(buffer) < size:

            if not self._running.is_set():
                return None

            if len(buffer) == 0:
                client.settimeout(None)
                try:
                    readable, _, _ = select.select([server, client], [], [], 0.5)
                except (OSError, ValueError):
                    return None

                if not self._running.is_set():
                    return None

                if not readable:
                    continue

                if server in readable:
                    if self._try_accept_reconnect(server):
                        return None
                    if client not in readable:
                        continue

                client.settimeout(2.0)
            else:
                client.settimeout(2.0)

            try:
                chunk = client.recv(size - len(buffer))
            except socket.timeout:
                with self._stats_lock:
                    self._stats.protocol_errors += 1
                self.log("Incomplete GCHK header timeout")
                return None

            if not chunk:
                if buffer:
                    with self._stats_lock:
                        self._stats.protocol_errors += 1
                    self.log("Incomplete GCHK header")
                return None

            buffer.extend(chunk)

            with self._stats_lock:
                self._stats.rx_bytes += len(chunk)

        client.settimeout(None)
        return bytes(buffer)

    # ==================================================
    # Logging
    # ==================================================

    def log(self, message: str) -> None:

        if self.on_log is not None:
            self.on_log(message)