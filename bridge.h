// bridge.h —— QWebChannel 桥对象（单独成头，moc 不啃 .cpp 里的长 raw string）
#pragma once
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QWidget>
#include <QDebug>
#include <functional>

extern QString g_answerPath;
extern QString g_engagedPath;

class Bridge : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    // 提交带「延迟放行」：答案不立刻落盘，先留 graceMs 给用户反悔；
    // 期间点撤销即完全作废（窗口不关），倒计时结束才真正写出并退出。
    // 悬停/聚焦到撤销条上会 hold(true) 暂停倒计时——正在读的人不该被时间抢走。
    Q_INVOKABLE void submit(const QString &json) {
        m_pending = QJsonDocument::fromJson(json.toUtf8()).object();
        m_pending["ts"] = QString::number(QDateTime::currentSecsSinceEpoch());
        m_pending["bridge"] = "webchannel";
        m_pending["grace_ms"] = qMax(0, m_graceMs);
        if (m_graceMs <= 0) { flush(); return; }
        m_armed = true;
        m_held = false;
        m_holdMs = 0;
        m_remain = m_graceMs;
        ensureTimer();
        m_timer->start();
    }

    Q_INVOKABLE bool revoke() {
        if (!m_armed) return false;
        m_armed = false;
        m_pending = QJsonObject();
        if (m_timer) m_timer->stop();
        qInfo().noquote() << "REVOKE 用户撤销了本次提交";
        return true;
    }

    // 暂停 / 继续倒计时（返回是否真的暂停了）
    Q_INVOKABLE bool hold(bool on) {
        if (!m_armed) return false;
        m_held = on;
        qInfo().noquote() << (on ? "HOLD 倒计时暂停" : "RESUME 倒计时继续");
        return true;
    }

    Q_INVOKABLE int graceMs() const { return m_graceMs; }

    void setGraceMs(int ms) { m_graceMs = qMax(0, ms); }

private:
    void ensureTimer() {
        if (m_timer) return;
        m_timer = new QTimer(this);
        m_timer->setInterval(100);
        QObject::connect(m_timer, &QTimer::timeout, this, [this] {
            if (!m_armed) return;
            if (m_held) {
                // 暂停有上限：光标停在撤销条上不应该把答案永远卡住
                m_holdMs += 100;
                if (m_holdMs > 15000) {
                    m_held = false;
                    qInfo().noquote() << "HOLD_TIMEOUT 暂停超 15 秒，强制继续";
                }
                return;
            }
            m_remain -= 100;
            if (m_remain <= 0) { m_timer->stop(); flush(); }
        });
    }

    void flush() {
        m_armed = false;
        if (m_pending.isEmpty()) return;
        if (m_timer) m_timer->stop();
        QFile f(g_answerPath);
        if (!f.open(QIODevice::WriteOnly)) { qCritical() << "写答案失败"; return; }
        f.write(QJsonDocument(m_pending).toJson(QJsonDocument::Indented));
        f.close();
        qInfo().noquote() << "ANSWER " << QJsonDocument(m_pending).toJson(QJsonDocument::Compact);
        m_pending = QJsonObject();
        QTimer::singleShot(60, qApp, &QApplication::quit);
    }

public:
    int m_graceMs = 0;
    bool m_armed = false;
    bool m_held = false;
    int m_holdMs = 0;
    int m_remain = 0;
    QTimer *m_timer = nullptr;
    QJsonObject m_pending;

    Q_INVOKABLE QString ping() { return "pong"; }

    // 人动过窗口（点、敲、聚焦输入）就摸一下 engaged：守护据此冻结到期时间。
    // 只在界面里留形态，不写"你还剩多少秒"这种催命的字。
    Q_INVOKABLE void engaged() {
        if (g_engagedPath.isEmpty()) return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        static qint64 last = 0;
        if (now - last < 700) return;          // 打字时别一秒摸十次
        last = now;
        QFile f(g_engagedPath);
        if (f.open(QIODevice::WriteOnly)) { f.write("1"); f.close(); }
    }

    // 页面报回"内容需要多高"，由宿主决定窗口高度（宽屏下尽量一屏放下，不用拖滚动条）
    std::function<void(int)> onFitHeight;
    Q_INVOKABLE void fitHeight(int need) { if (onFitHeight) onFitHeight(need); }

    // 表单里的 path/file 字段：原生选择器，返回绝对路径；取消返回空串
    Q_INVOKABLE QString pickPath(const QString &mode) {
        QWidget *parent = QApplication::activeWindow();
        if (mode == "dir" || mode == "directory")
            return QFileDialog::getExistingDirectory(parent, QStringLiteral("选择目录"), QDir::homePath());
        return QFileDialog::getOpenFileName(parent, QStringLiteral("选择文件"), QDir::homePath());
    }
};
