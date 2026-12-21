from enum import IntEnum


class AudioSource(IntEnum):
    NONE = 0
    SERVER = 1
    NET_RADIO = 2
    BT = 3


class PlayState(IntEnum):
    IDLE = 0
    BUFFERING = 1
    RUNNING = 2
    PAUSED = 3
    ERROR = 4


class BtConnState(IntEnum):
    DISCONNECTED = 0
    CONNECTING = 1
    CONNECTED = 2
    DISCONNECTING = 3


class Codec(IntEnum):
    NONE = 0
    MP3 = 1
    AAC = 2
    PCM = 3


class CommandId(IntEnum):
    NONE = 0

    STATUS = 1
    DIAG = 2

    SET_SRC_NONE = 3
    SET_SRC_SERVER = 4
    SET_SRC_NET_RADIO = 5
    SET_SRC_BT = 6

    SET_SRC_SERVER_CFG = 7
    SET_SRC_NET_RADIO_CFG = 8
    SET_SRC_BT_CFG = 9

    STOP = 10
    PAUSE = 11
    RESUME = 12
    SET_VOLUME = 13
    SET_META = 14


class ProtocolError(IntEnum):
    OK = 0

    # 1xx: Syntax / contract
    SYNTAX = 101
    UNKNOWN_CMD = 102
    MISSING_FIELD = 103
    RANGE = 104
    BUF_TOO_SMALL = 105

    # 2xx: State / mediator
    BUSY = 201
    INVALID_STATE = 202
    NOT_SUPPORTED = 203
    UNAVAILABLE = 204

    # 3xx: Subsystem
    PIPE_FAIL = 301
    UART_TX = 302
    BT_ERR = 303
    BT_TIMEOUT = 304
