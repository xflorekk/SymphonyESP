from dataclasses import dataclass


@dataclass
class AudioServerStats:

    rx_bytes: int = 0
    tx_bytes: int = 0

    chunks_requested: int = 0
    chunks_completed: int = 0
    short_chunks: int = 0

    protocol_errors: int = 0
    socket_errors: int = 0
    file_errors: int = 0

    current_offset: int = 0
    last_chunk_size: int = 0

    is_connected: bool = False
    eof_reached: bool = False

    def get_transferred_kib(self) -> float:
        return self.tx_bytes / 1024

    def get_transferred_mib(self) -> float:
        return self.tx_bytes / (1024 * 1024)

    def get_progress(self, file_size: int) -> float:

        if file_size <= 0:
            return 0.0

        progress = (
            self.current_offset / file_size
        ) * 100

        return min(100.0, progress)