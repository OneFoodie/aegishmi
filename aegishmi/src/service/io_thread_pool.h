#pragma once // 头文件保护

#include <QString>
#include <QVector>

class QThread;

namespace aegis::service {

// =============================================================================
// IoThreadPool —— 链路 I/O 线程池（规模化：200~500 条链路）
//
// 背景：原实现每条链路独占一条 QThread，500 条链路约 500 条线程，栈空间与
//       上下文切换都不可接受。这里把低速率链路复用到少量线程上：
//         - 共享池（light）：Modbus TCP / MQTT / EtherNet-IP / SCPI 轮询等；
//         - 独占池（heavy）：高频自定义帧、OPC UA 订阅、RTU 串口等重载链路。
//
// 线程数上限：
//   light = clamp(idealThreadCount()/2, 4, 12)
//   heavy = clamp(idealThreadCount()/4, 2, 8)
//   合计不超过 20 条，与验收指标一致。
//
// 线程约定：所有方法只能在主线程调用（DeviceService 的构造/析构都在主线程）。
// 共享线程在池的生命周期内常驻，release 只递减引用计数，不退出事件循环；
// 线程统一在池析构（进程退出）时 quit + wait + delete。
// =============================================================================
class IoThreadPool {
public:
    static IoThreadPool& instance();

    // 借一条已启动的线程；调用方用完后必须 release(thread)。
    // heavy=true 从独占池取（单链路优先独占），false 从共享池取（每线程最多 16 条）。
    QThread* acquire(bool heavy);
    void release(QThread* thread);

    int lightThreadCount() const { return light_.threads.size(); }
    int heavyThreadCount() const { return heavy_.threads.size(); }
    int totalThreadCount() const { return light_.threads.size() + heavy_.threads.size(); }

    // 协议是否偏向独占线程：
    //   高频自定义帧（>=1000Hz）、OPC UA 订阅、Modbus RTU 串口。
    static bool prefersExclusive(const QString& protocol, int sampleRateHz);

    ~IoThreadPool();

    IoThreadPool(const IoThreadPool&) = delete;
    IoThreadPool& operator=(const IoThreadPool&) = delete;

private:
    IoThreadPool();

    struct Pool {
        QVector<QThread*> threads;
        QVector<int> refs;   // 与 threads 一一对应的引用计数
        int maxThreads = 8;  // 池内最多线程数
        int softCap = 16;    // 单条线程建议承载的链路上限（超出后仍复用最空闲线程）
        const char* name = "io";
    };

    QThread* acquireFrom(Pool& pool);
    Pool* poolOf(QThread* thread);

    Pool light_;
    Pool heavy_;
};

} // namespace aegis::service
