#ifndef AEGIS_SIM_MODEL_H
#define AEGIS_SIM_MODEL_H

#include <functional>

namespace aegis::sim {

// 模拟器共享状态：各协议服务端通过回调读取/写回模拟量，
// 避免把 DeviceSimulator 的内部成员暴露给每个服务端。
struct SimModel {
    std::function<double()> voutMv;
    std::function<double()> ioutMa;
    std::function<void(double)> setVoutMv;
    std::function<void(double)> setIoutMa;
};

} // namespace aegis::sim

#endif // AEGIS_SIM_MODEL_H
