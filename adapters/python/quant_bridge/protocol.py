"""与C++ ipc_protocol.h逐字段一致；这里不共享内存，也不把Python对象交给C++。"""

from enum import IntEnum
import struct


class Kind(IntEnum):
    HELLO = 1
    PLAN = 2
    SUBMIT = 3
    REPORT = 4
    FAILURE = 5
    FINISHED = 6
    NEVER_SUBMITTED = 7  # 仅用于离线恢复证据
    DECISION_HELLO = 8
    ACCOUNT_STATE = 9
    PLAN_RESULT = 10
    GET_ACCOUNT = 11
    LOOKUP_PLAN = 12
    CANCEL_PLAN = 13
    CANCEL_SUBMIT = 14
    CANCEL_RESULT = 15


FRAME = struct.Struct("!4sHH9q")  # !表示网络字节序；q是有符号64位整数
SIZE = FRAME.size


def encode(kind, values=()):
    """把一条消息变成80字节。金额和数量必须已经是整数，不能隐式截断浮点数。"""
    values = tuple(values)
    if len(values) > 9 or any(
        type(x) is not int or not -(1 << 63) <= x < (1 << 63) for x in values
    ):
        raise ValueError("wire values must be at most nine int64 integers")
    return FRAME.pack(b"QTR1", 1, int(Kind(kind)), *(values + (0,) * (9 - len(values))))


def decode(frame):
    """只接受完整帧；类型和版本错误会终止会话，不能跳过坏字节继续猜边界。"""
    magic, version, kind, *values = FRAME.unpack(frame)
    if magic != b"QTR1" or version != 1:
        raise ValueError("invalid IPC magic/version")
    return Kind(kind), tuple(values)


class Decoder:
    """增量解码器：一次recv可能半帧，也可能多帧；剩余字节留到下次继续。"""

    def __init__(self):
        self.buffer = bytearray()

    def feed(self, chunk):
        if len(self.buffer) + len(chunk) > SIZE * 128:
            raise ValueError("IPC receive buffer limit exceeded")
        self.buffer.extend(chunk)
        result = []
        while len(self.buffer) >= SIZE:
            result.append(decode(self.buffer[:SIZE]))
            del self.buffer[:SIZE]
        return result

    def finish(self):
        if self.buffer:
            raise ValueError("IPC disconnected in the middle of a frame")
