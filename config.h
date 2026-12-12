// config.h —— ask-gateway 的共享配置（~/.config/ask-gateway/config.json）
// 托盘、窗口、宿主都读写这一份；字段缺失即用默认值，不做严格校验。
#pragma once
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QStandardPaths>
#include <QString>

static inline QString cfgPath() {
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/ask-gateway/config.json";
}

static inline QJsonObject cfgLoad() {
    QFile f(cfgPath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

static inline bool cfgSave(const QJsonObject &o) {
    const QString p = cfgPath();
    QDir().mkpath(QFileInfo(p).absolutePath());
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    f.close();
    QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

static inline QJsonValue cfgGet(const QString &key, const QJsonValue &def = {}) {
    const QJsonObject o = cfgLoad();
    return o.contains(key) ? o.value(key) : def;
}

static inline void cfgSet(const QString &key, const QJsonValue &v) {
    QJsonObject o = cfgLoad();
    o[key] = v;
    cfgSave(o);
}
