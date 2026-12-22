#pragma once // 头文件保护

#include "service/protocol/protocol_driver.h"

#include <QHash>
#include <QString>
#include <QStringList>

#include <memory>

namespace aegis::service {

// =============================================================================
// ProtocolRegistry —— 协议驱动注册表
//
// 驱动在构造时静态注册（编译期表），不从用户目录动态加载，避免任意代码执行。
// 当前仅注册 SCPI 本地驱动；P0 迁移时在此追加 libmodbus/Paho/EIPScanner 适配。
// 查找 key 忽略大小写与首尾空白。
// =============================================================================
class ProtocolRegistry {
public:
    static ProtocolRegistry& instance();

    // 注册驱动；key 为空、重复或 driver 为空时返回 false。
    bool registerDriver(std::unique_ptr<ProtocolDriver> driver);

    ProtocolDriver* find(const QString& key) const;
    QStringList keys() const;

    // 未知协议返回 readable=false 的空能力，避免上层误判为可用。
    ProtocolCapabilities capabilities(const QString& key) const;
    QJsonObject optionSchema(const QString& key) const;

    // 按 backend 创建客户端；未知协议或该驱动不支持的 backend 返回 nullptr 并写 error。
    IProtocolClient* createClient(const QString& key, BackendKind kind,
                                  QObject* parent = nullptr,
                                  QString* error = nullptr) const;

private:
    ProtocolRegistry();
    Q_DISABLE_COPY(ProtocolRegistry)

    static QString normalize(const QString& key);

    QHash<QString, std::shared_ptr<ProtocolDriver>> drivers_;
};

} // namespace aegis::service
