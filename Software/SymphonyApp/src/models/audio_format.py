from dataclasses import dataclass


@dataclass
class AudioFormat:
    sample_rate: int = 0
    channels: int = 0
    bits: int = 0