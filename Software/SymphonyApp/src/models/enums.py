from enum import IntEnum


class AppState(IntEnum):
    INIT = 0
    IDLE = 1
    CONNECTING = 2
    BUFFERING = 3
    PLAYING = 4
    PAUSED = 5
    ERROR = 6
    SAFE = 7


class Codec(IntEnum):
    MP3 = 0
    AAC = 1
    PCM = 2
    NONE = 3


class CommandId(IntEnum):
    PLAY_TCP_STREAM = 0
    PLAY_NET_RADIO = 1
    PLAY_I2S_DIN = 2

    PLAY = 3
    STOP = 4
    PAUSE = 5
    RESUME = 6

    SET_VOLUME = 7

    GET_STATUS = 8
    GET_DIAG = 9


class EventId(IntEnum):
    PIPELINE_STATE_CHANGED = 0
    PIPELINE_FORMAT_CHANGED = 1
    PIPELINE_EOS = 2
    PIPELINE_ERROR = 3

    WIFI_GOT_IP = 4
    WIFI_LOST_IP = 5
    WIFI_CONNECTED = 6
    WIFI_DISCONNECTED = 7

    CTRL_SRV_NEW_CLIENT = 8
    CTRL_SRV_DELETE_CLIENT = 9

    DESTROY_REQ = 10

    AUDIO_VOLUME_CHANGED = 11
    AUDIO_SOURCE_CHANGED = 12


class ProtocolError(IntEnum):
    OK = 0
    SYNTAX = -1
    UNKNOWN_CMD = -2
    MISSING_FIELD = -3
    RANGE = -4
    BUF_TOO_SMALL = -5