#pragma once

#include <QString>
#include <QtGlobal>

#include <cstdint>

namespace aegis::engine {

// 与 Windows OVERLAPPED 等尺寸的对齐存储（仅由 IOCP 传输层解释）。
struct alignas(8) IoOverlapped {
    std::uint64_t data[4] = {0, 0, 0, 0};

    void reset()
    {
        data[0] = 0;
        data[1] = 0;
        data[2] = 0;
        data[3] = 0;
    }
};

struct IocpCompletion {
    void* key = nullptr;
    void* overlapped = nullptr;
    quint32 bytes = 0;
};

// 原生 Windows IOCP TCP 异步传输层：
//   - ConnectEx 异步建连；
//   - WSARecv / WSASend 异步收发；
//   - 完成包由分片线程通过 GetQueuedCompletionStatusEx 统一回收。
class IocpTransport {
public:
    static bool ensureInitialized(QString* error = nullptr);

    static void* createCompletionPort();
    static void closeCompletionPort(void* port);
    static bool associate(void* port, quintptr socket, void* completionKey,
                          QString* error = nullptr);

    static quintptr createSocket(QString* error = nullptr);
    static void closeSocket(quintptr socket);

    static bool connectAsync(quintptr socket, const QString& host, quint16 port,
                             IoOverlapped* overlapped, quint32* bytesSent,
                             QString* error = nullptr);
    static void finishConnect(quintptr socket);

    static bool recvAsync(quintptr socket, char* buffer, int length,
                          IoOverlapped* overlapped, quint32* flags,
                          quint32* bytesReceived, QString* error = nullptr);
    static bool sendAsync(quintptr socket, const char* data, int length,
                          IoOverlapped* overlapped, quint32* bytesSent,
                          QString* error = nullptr);

    static void cancelIo(quintptr socket);
    static bool overlappedResult(quintptr socket, void* overlapped,
                                 quint32* bytes, int* error);

    // 最多回收 maxCount 个完成包；返回数量，0 表示超时，-1 表示端口异常。
    static int poll(void* port, IocpCompletion* out, int maxCount, int timeoutMs);
    static bool postWake(void* port, void* key);

    static QString errorText(int code);
};

} // namespace aegis::engine
