import select
import socket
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

        try:

            server.bind(
                (self.host, self.port)
            )

            server.listen(1)
            server.settimeout(0.5)

        except OSError:

            server.close()
            raise

        with self._stats_lock:

            self._stats = AudioServerStats()

        with self._socket_lock:

            self._server_socket = server
            self._running.set()

        self._thread = threading.Thread(
            target=self._server_loop,
            args=(server,),
            daemon=True
        )

        self._thread.start()

        self.log(
            f"Audio server started: "
            f"{self.host}:{self.port}"
        )

        self.log(
            f"Audio file: {self.file_path.name}"
        )

        self.log(
            f"File size: {self._file_size} bytes"
        )

    def stop(self) -> None:

        self._running.clear()

        with self._socket_lock:

            client = self._client_socket
            server = self._server_socket

        for sock in (client, server):

            if sock is not None:

                try:
                    sock.shutdown(socket.SHUT_RDWR)

                except OSError:
                    pass

                sock.close()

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

                try:

                    client, address = server.accept()

                except socket.timeout:

                    continue

                with self._socket_lock:

                    if not self._running.is_set():

                        client.close()
                        break

                    self._client_socket = client

                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                client.settimeout(5.0)

                try:

                    with client:

                        if (
                            self.allowed_client_ip is not None
                            and address[0] != self.allowed_client_ip
                        ):

                            self.log(
                                f"Rejected audio client: "
                                f"{address[0]}"
                            )

                            continue

                        with self._stats_lock:

                            self._stats.is_connected = True
                            self._stats.eof_reached = False
                            self._stats.current_offset = 0

                        self.log(
                            f"Audio client connected: "
                            f"{address[0]}:{address[1]}"
                        )

                        self._handle_client(client)

                except OSError as error:

                    if self._running.is_set():

                        with self._stats_lock:

                            self._stats.socket_errors += 1

                        self.log(
                            f"Audio client error: {error}"
                        )

                finally:

                    with self._socket_lock:

                        self._client_socket = None

                    with self._stats_lock:

                        self._stats.is_connected = False

                    self.log(
                        "Audio client disconnected"
                    )

        except OSError as error:

            if self._running.is_set():

                with self._stats_lock:

                    self._stats.socket_errors += 1

                self.log(
                    f"Audio server error: {error}"
                )

        finally:

            server.close()

            with self._socket_lock:

                self._server_socket = None
                self._running.clear()

    # ==================================================
    # Audio protocol
    # ==================================================

    def _handle_client(
        self,
        client: socket.socket
    ) -> None:

        try:

            audio_file = self.file_path.open("rb")

        except OSError as error:

            with self._stats_lock:

                self._stats.file_errors += 1

            client.sendall(
                AudioResponse.build_error()
            )

            self.log(
                f"File open error: {error}"
            )

            return

        with audio_file:

            while self._running.is_set():

                header = self._recv_exact(
                    client,
                    REQ_HEADER_SIZE
                )

                if header is None:
                    return

                try:

                    request = AudioRequest.from_bytes(
                        header
                    )

                except ValueError as error:

                    with self._stats_lock:

                        self._stats.protocol_errors += 1

                    client.sendall(
                        AudioResponse.build_error()
                    )

                    self.log(
                        f"Protocol error: {error}"
                    )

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

                    data = audio_file.read(
                        chunk_size
                    )

                except OSError as error:

                    with self._stats_lock:

                        self._stats.file_errors += 1

                    client.sendall(
                        AudioResponse.build_error()
                    )

                    self.log(
                        f"File read error: {error}"
                    )

                    return

                # End of stream

                if not data:

                    client.sendall(
                        AudioResponse.build_eof()
                    )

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

                response = AudioResponse.build_chunk(
                    data
                )

                client.sendall(response)

                with self._stats_lock:

                    self._stats.tx_bytes += len(data)

                    self._stats.chunks_completed += 1

                    self._stats.current_offset = (
                        request.offset + len(data)
                    )

                    self._stats.last_chunk_size = len(data)

                    self._stats.eof_reached = False

                    if len(data) < request.length:

                        self._stats.short_chunks += 1

    # ==================================================
    # TCP receive
    # ==================================================

    def _recv_exact(
        self,
        client: socket.socket,
        size: int
    ) -> bytes | None:

        buffer = bytearray()

        while len(buffer) < size:

            if not self._running.is_set():
                return None

            try:

                chunk = client.recv(
                    size - len(buffer)
                )

            except socket.timeout:

                continue

            if not chunk:

                if buffer:

                    with self._stats_lock:

                        self._stats.protocol_errors += 1

                    self.log(
                        "Incomplete GCHK header"
                    )

                return None

            buffer.extend(chunk)

            with self._stats_lock:

                self._stats.rx_bytes += len(chunk)

        return bytes(buffer)

    # ==================================================
    # Logging
    # ==================================================

    def log(self, message: str) -> None:

        if self.on_log is not None:

            self.on_log(message)