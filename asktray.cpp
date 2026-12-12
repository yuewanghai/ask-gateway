// asktray —— ask-gateway 的托盘（控制面，独立进程）
//
// 只做三件事：显示宿主状态、改主题/标题栏、开关自启与守护。
// 不承载提问窗口（窗口是 askwin 的一次性进程），所以托盘崩了也不会丢问题。
//
//   asktray                 常驻托盘（systemd 里跑）
//   asktray --status        打印宿主 health
//   asktray --set-theme aurora|cyber|paper|graphite
//   asktray --set-decor integrated|native
//   asktray --remember on|off
//   asktray --reset-position
#include <QActionGroup>
#include <QElapsedTimer>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLinearGradient>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QStandardPaths>
#include <QToolButton>
#include <QVBoxLayout>
#include <cstdio>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QLockFile>
#include <QGuiApplication>
#include <QMenu>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QScreen>
#include <QMessageBox>
#include <QPainter>
#include <QProcess>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QVariant>


#include <QWindow>
#include <functional>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include "config.h"
#include "ask_icon.h"



static QString themeAccent(const QString &t);
static QPixmap askPixmap();

// policy.json 里的「总是允许 / 总是拒绝」是单向门：点过一次之后，
// 界面上再也找不到它，也就没法改回来。台账就是那扇回门。
static QString policyFile() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
           + "/ask-gateway/policy.json";
}

static bool dropPolicyRule(const QString &key, bool isDeny) {
    QFile f(policyFile());
    if (!f.open(QIODevice::ReadOnly)) return false;
    QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    f.close();
    bool changed = false;
    if (isDeny) {
        QJsonArray out;
        for (const auto &v : root.value("deny").toArray()) {
            if (v.toObject().value("pattern").toString() == key) { changed = true; continue; }
            out.append(v);
        }
        root["deny"] = out;
    } else {
        QJsonObject rules = root.value("rules").toObject();
        changed = rules.contains(key);
        rules.remove(key);
        root["rules"] = rules;
    }
    if (!changed) return false;
    QDir().mkpath(QFileInfo(policyFile()).absolutePath());
    QFile o(policyFile());
    if (!o.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    o.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    o.close();
    QFile::setPermissions(policyFile(), QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

// ---------- 角标：托盘不可用时的可见入口（圆角小钮，贴在屏右下） ----------
class Chip : public QWidget {
public:
    explicit Chip(std::function<void(QPoint)> onClick) : m_click(std::move(onClick)) {
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::NoDropShadowWindowHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setFixedSize(46, 46);
        setCursor(Qt::PointingHandCursor);
        setToolTip(QString::fromUtf8("ask-gateway · 点一下是设置，拖一下是挪位置"));
        const QJsonObject pos = cfgGet("chip_pos").toObject();
        if (pos.contains("x")) move(pos.value("x").toInt(), pos.value("y").toInt());
        else if (const QScreen *sc = QGuiApplication::primaryScreen()) {
            const QRect g = sc->availableGeometry();
            move(g.right() - 70, g.bottom() - 90);
        }
    }
    void reload() {
        const QJsonObject pos = cfgGet("chip_pos").toObject();
        if (pos.contains("x")) move(pos.value("x").toInt(), pos.value("y").toInt());
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        // 与托盘、窗口、桌面启动器共用同一张图标，视觉上才是一个产品
        const QPixmap pm = askPixmap();
        if (!pm.isNull()) {
            p.drawPixmap(rect(), pm);
            return;
        }
        // 图标解码失败时的兜底：仍留一个可点的圆钮
        const QString t = cfgGet("theme", "doubao-light").toString();
        QLinearGradient g(0, 0, width(), height());
        g.setColorAt(0, QColor(themeAccent(t)));
        g.setColorAt(1, QColor("#2b3a63"));
        p.setBrush(g);
        p.setPen(Qt::NoPen);
        p.drawEllipse(QRectF(3, 3, width() - 6, height() - 6));
        p.setBrush(QColor("#eef2ff"));
        for (int i = 0; i < 3; ++i) p.drawEllipse(QPointF(15 + i * 8, height() / 2.0), 2.6, 2.6);
    }
    void mousePressEvent(QMouseEvent *e) override {
        m_press = e->globalPosition().toPoint();
        m_start = pos();
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (!(e->buttons() & Qt::LeftButton)) return;
        const QPoint d = e->globalPosition().toPoint() - m_press;
        if (d.manhattanLength() > 4) { m_drag = true; move(m_start + d); }
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (m_drag) {
            cfgSet("chip_pos", QJsonObject{{"x", x()}, {"y", y()}});
            m_drag = false;
            return;
        }
        if (e->button() == Qt::LeftButton || e->button() == Qt::RightButton)
            m_click(e->globalPosition().toPoint());
    }
private:
    std::function<void(QPoint)> m_click;
    QPoint m_press, m_start;
    bool m_drag = false;
};

// ---------- XEmbed 托盘图标（Deepin 的托盘只认 XEmbed，不渲染第三方 SNI） ----------
class XTrayIcon {
public:
    XTrayIcon(std::function<void(QPoint)> onClick, std::function<void()> repaint)
        : m_click(std::move(onClick)), m_repaint(std::move(repaint)) {
        m_dpy = XOpenDisplay(nullptr);
        if (!m_dpy) return;
        const int scr = DefaultScreen(m_dpy);
        m_win = XCreateSimpleWindow(m_dpy, RootWindow(m_dpy, scr), 0, 0, 24, 24, 0, 0, 0);
        long info[2] = {0, 1};   // version 0, XEMBED_MAPPED
        const Atom xi = XInternAtom(m_dpy, "_XEMBED_INFO", False);
        XChangeProperty(m_dpy, m_win, xi, xi, 32, PropModeReplace, (unsigned char *)info, 2);
        XSelectInput(m_dpy, m_win, ExposureMask | ButtonPressMask | StructureNotifyMask | EnterWindowMask);

        const Atom sel = XInternAtom(m_dpy, "_NET_SYSTEM_TRAY_S0", False);
        const Window owner = XGetSelectionOwner(m_dpy, sel);
        if (!owner) { XDestroyWindow(m_dpy, m_win); m_win = 0; return; }
        XClientMessageEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = ClientMessage;
        ev.window = owner;
        ev.message_type = XInternAtom(m_dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
        ev.format = 32;
        ev.data.l[0] = CurrentTime;
        ev.data.l[1] = 0;            // SYSTEM_TRAY_REQUEST_DOCK
        ev.data.l[2] = m_win;
        XSendEvent(m_dpy, owner, False, NoEventMask, (XEvent *)&ev);
        XMapWindow(m_dpy, m_win);
        XFlush(m_dpy);
        m_gc = XCreateGC(m_dpy, m_win, 0, nullptr);
        m_pix = XCreatePixmap(m_dpy, m_win, 24, 24, (unsigned)DefaultDepth(m_dpy, scr));
    }
    ~XTrayIcon() {
        if (m_dpy) {
            if (m_win) XDestroyWindow(m_dpy, m_win);
            XCloseDisplay(m_dpy);
        }
    }
    bool ok() const { return m_dpy && m_win; }

    void setPixmap(const QPixmap &pm) {
        if (!ok()) return;
        QImage img = pm.toImage().convertToFormat(QImage::Format_RGB32);
        if (img.size() != QSize(24, 24)) img = img.scaled(24, 24, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                                .convertToFormat(QImage::Format_RGB32);
        XImage *xi = XCreateImage(m_dpy, DefaultVisual(m_dpy, DefaultScreen(m_dpy)),
                                  (unsigned)DefaultDepth(m_dpy, DefaultScreen(m_dpy)), ZPixmap, 0,
                                  (char *)img.bits(), 24, 24, 32, 0);
        if (!xi) return;
        XPutImage(m_dpy, m_pix, m_gc, xi, 0, 0, 0, 0, 24, 24);
        xi->data = nullptr;
        XDestroyImage(xi);
        XSetWindowBackgroundPixmap(m_dpy, m_win, m_pix);
        XClearWindow(m_dpy, m_win);
        XFlush(m_dpy);
    }

    void poll() {
        if (!ok()) return;
        while (XPending(m_dpy)) {
            XEvent e;
            XNextEvent(m_dpy, &e);
            if (e.type == Expose) {
                XClearWindow(m_dpy, m_win);
            } else if (e.type == ButtonPress) {
                m_click(QCursor::pos());
            } else if (e.type == DestroyNotify) {
                m_win = 0;
            }
        }
    }

private:
    Display *m_dpy = nullptr;
    Window m_win = 0;
    GC m_gc = nullptr;
    Pixmap m_pix = 0;
    std::function<void(QPoint)> m_click;
    std::function<void()> m_repaint;
};

static QString sockPath() {
    return qEnvironmentVariable("ASKD_SOCK", QString("/run/user/1000/askd.sock"));
}

static QJsonObject askdCall(const QJsonObject &req, int waitMs = 1500) {
    QLocalSocket s;
    s.connectToServer(sockPath());
    if (!s.waitForConnected(1200)) return {};
    s.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + QByteArray("\n"));
    s.flush();
    QElapsedTimer t; t.start();
    while (t.elapsed() < waitMs) {
        if (s.canReadLine())
            return QJsonDocument::fromJson(s.readLine()).object();
        s.waitForReadyRead(200);
    }
    return {};
}

static QString askdBin() {
    const QString sib = QCoreApplication::applicationDirPath() + "/askd";
    if (QFile::exists(sib)) return sib;
    return QStringLiteral("askd");
}

static QString themeAccent(const QString &t) {
    if (t == "doubao-light") return "#3C8CFF";
    if (t == "aurora") return "#7aa2ff";
    if (t == "cyber")  return "#00e5ff";
    if (t == "paper")  return "#8a5a2b";
    return "#5b8cff";
}

static QIcon trayIcon(const QString &theme);

static bool ensureIconFile(const QString &theme) {
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/icons/hicolor";
    bool any = false;
    for (int sz : {16, 22, 24, 32, 48, 64}) {
        const QString p = QString("%1/%2x%2/apps/ask-gateway.png").arg(base).arg(sz);
        QDir().mkpath(QFileInfo(p).absolutePath());
        any |= trayIcon(theme).pixmap(sz, sz).save(p, "PNG");
    }
    return any;
}

// 全产品只有这一张图标：托盘、右下角角标、窗口、桌面入口都用它
static QPixmap askPixmap() {
    static QPixmap cached;
    if (cached.isNull()) {
        const QByteArray raw = QByteArray::fromBase64(QByteArray(ASK_ICON_B64));
        cached.loadFromData(raw, "PNG");
    }
    return cached;
}

static QIcon trayIcon(const QString &) {
    const QPixmap pm = askPixmap();
    return pm.isNull() ? QIcon() : QIcon(pm);
}

static QString sysctl(const QStringList &args) {
    QProcess p;
    p.start("systemctl", QStringList{"--user"} + args);
    if (!p.waitForFinished(4000)) { p.kill(); return "timeout"; }
    return (p.readAllStandardOutput() + p.readAllStandardError()).trimmed();
}

static bool serviceEnabled(const QString &unit) {
    return sysctl({"is-enabled", unit}) == "enabled";
}

// ---------- 待答箱窗口：一次看全 ----------
// 以前是二级菜单，一条问题一层子菜单，十张票就要点十几次才能扫一遍，
// 而且看不出谁在等、谁已经按默认放行了。窗口里一屏列完，行内直接操作。
static QString agoText(qint64 ts) {
    if (ts <= 0) return QString::fromUtf8("时间未知");
    const qint64 d = QDateTime::currentSecsSinceEpoch() - ts;
    if (d < 60) return QString::fromUtf8("刚刚");
    if (d < 3600) return QString::fromUtf8("%1 分钟前").arg(d / 60);
    if (d < 86400) return QString::fromUtf8("%1 小时前").arg(d / 3600);
    return QDateTime::fromSecsSinceEpoch(ts).toString("MM-dd HH:mm");
}

class PendingWin : public QWidget {
public:
    explicit PendingWin(QWidget *parent = nullptr) : QWidget(parent) {
        setWindowTitle(QString::fromUtf8("待答箱"));
        setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_DeleteOnClose);
        resize(660, 580);

        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        auto *card = new QFrame(this);
        card->setObjectName("card");
        outer->addWidget(card);
        auto *v = new QVBoxLayout(card);
        v->setContentsMargins(0, 0, 0, 0);
        v->setSpacing(0);

        auto *head = new QWidget(card);
        head->setObjectName("head");
        head->setFixedHeight(56);
        head->installEventFilter(this);
        auto *hl = new QHBoxLayout(head);
        hl->setContentsMargins(20, 0, 14, 0);
        hl->setSpacing(8);
        auto *dot = new QLabel(QString::fromUtf8("\u25CF"), head);
        dot->setObjectName("dot");
        m_sub = new QLabel(head);
        m_sub->setObjectName("sub");
        auto *ttl = new QLabel(QString::fromUtf8("待答箱"), head);
        ttl->setObjectName("ttl");
        hl->addWidget(dot, 0);
        hl->addWidget(ttl, 0);
        hl->addWidget(m_sub, 1);
        auto *rf = new QToolButton(head);
        rf->setText(QString::fromUtf8("刷新"));
        rf->setObjectName("mini");
        rf->setCursor(Qt::PointingHandCursor);
        rf->setFocusPolicy(Qt::NoFocus);
        connect(rf, &QToolButton::clicked, this, [this] { reload(); });
        auto *x = new QToolButton(head);
        x->setText(QString::fromUtf8("\u2715"));
        x->setObjectName("mini");
        x->setCursor(Qt::PointingHandCursor);
        x->setFocusPolicy(Qt::NoFocus);
        connect(x, &QToolButton::clicked, this, [this] { close(); });
        hl->addWidget(rf, 0);
        hl->addWidget(x, 0);
        v->addWidget(head);

        m_scroll = new QScrollArea(card);
        m_scroll->setWidgetResizable(true);
        m_scroll->setFrameShape(QFrame::NoFrame);
        m_scroll->setObjectName("scroll");
        m_body = new QWidget(m_scroll);
        m_body->setObjectName("body");
        m_list = new QVBoxLayout(m_body);
        m_list->setContentsMargins(18, 16, 18, 16);
        m_list->setSpacing(10);
        m_scroll->setWidget(m_body);
        v->addWidget(m_scroll, 1);

        auto *foot = new QWidget(card);
        foot->setObjectName("foot");
        auto *fl = new QHBoxLayout(foot);
        fl->setContentsMargins(18, 10, 18, 14);
        m_foot = new QLabel(foot);
        m_foot->setObjectName("foottxt");
        fl->addWidget(m_foot, 1);
        auto *all = new QPushButton(QString::fromUtf8("全部忘掉…"), foot);
        all->setObjectName("ghost");
        all->setCursor(Qt::PointingHandCursor);
        connect(all, &QPushButton::clicked, this, &PendingWin::forgetAll);
        fl->addWidget(all, 0);
        v->addWidget(foot);

        applyStyle();
        reload();
        if (const QScreen *sc = QGuiApplication::primaryScreen()) {
            const QRect g = sc->availableGeometry();
            move(g.center() - rect().center());
        }
    }

    void reload() {
        const QJsonObject r = askdCall({{"op", "tickets"}}, 1500);
        const QJsonArray items = r.value("pending").toArray();
        while (QLayoutItem *it = m_list->takeAt(0)) {
            if (QWidget *w = it->widget()) w->deleteLater();
            delete it;
        }
        int nRun = 0, nDefer = 0, nAuto = 0;
        for (const auto &val : items) {
            const QJsonObject t = val.toObject();
            const QString st = t.value("state").toString();
            if (st == "running" || st == "queued") nRun++;
            else if (st == "auto") nAuto++;
            else nDefer++;
            m_list->addWidget(buildRow(t));
        }
        if (items.isEmpty()) {
            auto *e = new QLabel(QString::fromUtf8("没有挂着的问题。"), m_body);
            e->setObjectName("empty");
            e->setAlignment(Qt::AlignCenter);
            m_list->addWidget(e, 1);
        }
        m_list->addStretch(1);
        m_sub->setText(QString::fromUtf8("%1 待答 · %2 已放行%3")
                           .arg(nDefer).arg(nAuto)
                           .arg(nRun ? QString::fromUtf8(" · %1 正在问").arg(nRun) : QString()));
        m_foot->setText(nDefer + nAuto + nRun == 0
                            ? QString::fromUtf8("答完的问题不进这里，可在「最近记录」里查")
                            : QString::fromUtf8("共 %1 条 · 点「打开续答」会重新弹出该问题")
                                  .arg(nDefer + nAuto + nRun));
    }

protected:
    bool eventFilter(QObject *o, QEvent *e) override {
        if (e->type() == QEvent::MouseButtonPress) {
            auto *me = static_cast<QMouseEvent *>(e);
            if (me->button() == Qt::LeftButton) {
                if (auto *h = windowHandle()) h->startSystemMove();
            }
        }
        return QWidget::eventFilter(o, e);
    }

private:
    QWidget *buildRow(const QJsonObject &t) {
        const QString id = t.value("id").toString();
        const QString st = t.value("state").toString();
        QString head = t.value("headline").toString();
        if (head.isEmpty()) head = QString::fromUtf8("（没有标题）");
        const QString key = t.value("key").toString();
        const QString src = t.value("source").toString();
        const QString dflt = t.value("default").toString();
        const int waits = t.value("waits").toInt();

        auto *row = new QFrame(m_body);
        row->setObjectName("row");
        auto *rowLay = new QHBoxLayout(row);
        rowLay->setContentsMargins(14, 11, 14, 11);
        rowLay->setSpacing(12);
        auto *left = new QVBoxLayout;
        left->setSpacing(5);

        auto *top = new QHBoxLayout;
        top->setSpacing(6);
        auto *h = new QLabel(head, row);
        h->setObjectName("hl");
        h->setWordWrap(true);
        top->addWidget(h, 1);
        if (t.value("quiet").toBool(false)) {
            auto *tag = new QLabel(QString::fromUtf8("静默入箱"), row);
            tag->setObjectName("tagwarn");
            top->addWidget(tag, 0, Qt::AlignTop);
        }
        if (st == "auto" || t.value("auto").toBool(false)) {
            auto *tag = new QLabel(QString::fromUtf8("已按默认放行"), row);
            tag->setObjectName("tag");
            top->addWidget(tag, 0, Qt::AlignTop);
        }
        if (st == "running") {
            auto *tag = new QLabel(QString::fromUtf8("窗口已弹出"), row);
            tag->setObjectName("tag");
            top->addWidget(tag, 0, Qt::AlignTop);
        } else if (st == "queued") {
            auto *tag = new QLabel(QString::fromUtf8("排队中"), row);
            tag->setObjectName("tag");
            top->addWidget(tag, 0, Qt::AlignTop);
        }
        left->addLayout(top);

        QStringList meta{agoText(qint64(t.value("ts").toDouble()))};
        if (!src.isEmpty()) meta << QString::fromUtf8("来源 %1").arg(src);
        if (!key.isEmpty()) meta << QString::fromUtf8("key %1").arg(key);
        if (waits > 1) meta << QString::fromUtf8("第 %1 次等").arg(waits);
        if (!dflt.isEmpty() && (st == "auto" || t.value("auto").toBool(false)))
            meta << QString::fromUtf8("默认：%1").arg(dflt.left(24));
        auto *ml = new QLabel(meta.join(QString::fromUtf8(" · ")), row);
        ml->setObjectName("meta");
        ml->setWordWrap(true);
        left->addWidget(ml);
        rowLay->addLayout(left, 1);

        if (st != "running" && st != "queued") {
            auto *bl = new QHBoxLayout;
            bl->setSpacing(8);
            auto *op = new QPushButton(QString::fromUtf8("打开续答"), row);
            op->setObjectName("primary");
            op->setCursor(Qt::PointingHandCursor);
            op->setFocusPolicy(Qt::NoFocus);
            connect(op, &QPushButton::clicked, this, [this, id] {
                QProcess::startDetached(askdBin(), {"--resume", id});
                close();      // 窗口让位给提问本身，别叠在上面
            });
            auto *fg = new QPushButton(QString::fromUtf8("忘掉"), row);
            fg->setObjectName("ghost");
            fg->setCursor(Qt::PointingHandCursor);
            fg->setFocusPolicy(Qt::NoFocus);
            connect(fg, &QPushButton::clicked, this, [this, id] {
                askdCall({{"op", "forget"}, {"id", id}}, 1200);
                reload();
            });
            bl->addWidget(op, 0);
            bl->addWidget(fg, 0);
            rowLay->addLayout(bl, 0);
        }
        return row;
    }

    void forgetAll() {
        const QJsonObject r = askdCall({{"op", "tickets"}}, 1500);
        QStringList ids;
        for (const auto &v : r.value("pending").toArray()) {
            const QJsonObject t = v.toObject();
            const QString st = t.value("state").toString();
            if (st == "deferred" || st == "auto") ids << t.value("id").toString();
        }
        if (ids.isEmpty()) { notifyNothing(); return; }
        const auto yes = QMessageBox::question(
            this, QString::fromUtf8("全部忘掉"),
            QString::fromUtf8("要从待答箱移除 %1 条吗？\n已答过的记录不受影响。").arg(ids.size()),
            QMessageBox::No | QMessageBox::Yes, QMessageBox::No);
        if (yes != QMessageBox::Yes) return;
        for (const QString &id : ids) askdCall({{"op", "forget"}, {"id", id}}, 1200);
        reload();
    }
    void notifyNothing() {
        m_foot->setText(QString::fromUtf8("本来就没有可移除的条目"));
    }

    void applyStyle() {
        const QString t = cfgGet("theme", "doubao-light").toString();
        QString bg = "#FFFFFF", fg = "#1A1D24", line = "#E6E8EE", sel = "#EEF4FF";
        bool dark = false;
        if (t == "graphite") { bg = "#171a21"; fg = "#e7eaf0"; line = "#2b313c"; sel = "#24304a"; dark = true; }
        if (t == "aurora") { bg = "#141d33"; fg = "#e8eeff"; line = "#2c3d63"; sel = "#22325a"; dark = true; }
        if (t == "cyber")  { bg = "#0e0f18"; fg = "#ece9ff"; line = "#2a2440"; sel = "#1b1630"; dark = true; }
        if (t == "paper")  { bg = "#fffdf8"; fg = "#221f1a"; line = "#ddd6c8"; sel = "#ece7db"; }
        const QString rowBg = dark ? "#1d232d" : "#FBFCFE";
        const QString rowLine = dark ? "#2c3441" : "#E9EDF5";
        const QString dim = dark ? "#98a2b3" : "#8A90A0";
        const QString acc = themeAccent(t);
        setStyleSheet(QString(
            "QFrame#card{background:%1;border:1px solid %2;border-radius:14px}"
            "QWidget#head{background:transparent;border-bottom:1px solid %2}"
            "QLabel#ttl{color:%3;font-size:14px;font-weight:600}"
            "QLabel#dot{color:%8;font-size:14px}"
            "QLabel#sub{color:%6;font-size:12px;padding-left:6px}"
            "QToolButton#mini{color:%6;border:0;background:transparent;font-size:12px;"
            "padding:4px 8px;border-radius:6px}"
            "QToolButton#mini:hover{background:%4;color:%3}"
            "QScrollArea#scroll,QWidget#body{background:transparent}"
            "QFrame#row{background:%5;border:1px solid %7;border-radius:10px}"
            "QLabel#hl{color:%3;font-size:13px;font-weight:600}"
            "QLabel#meta{color:%6;font-size:11.5px}"
            "QLabel#tag{color:%8;background:%4;border-radius:5px;padding:2px 7px;font-size:11px}"
            "QLabel#tagwarn{color:#9A5B00;background:#FFF4E0;border-radius:5px;padding:2px 7px;font-size:11px}"
            "QLabel#empty{color:%6;font-size:12.5px;padding:40px 0}"
            "QPushButton#primary{background:%8;color:#FFFFFF;border:0;border-radius:7px;"
            "padding:6px 14px;font-size:12px}"
            "QPushButton#primary:hover{background:%8;opacity:.9}"
            "QPushButton#ghost{background:transparent;color:%6;border:1px solid %7;"
            "border-radius:7px;padding:6px 14px;font-size:12px}"
            "QPushButton#ghost:hover{color:%3;border-color:%8}"
            "QWidget#foot{background:transparent;border-top:1px solid %7}"
            "QLabel#foottxt{color:%6;font-size:11.5px}")
            .arg(bg, line, fg, sel, rowBg, dim, rowLine, acc));
    }

    QScrollArea *m_scroll = nullptr;
    QWidget *m_body = nullptr;
    QVBoxLayout *m_list = nullptr;
    QLabel *m_sub = nullptr;
    QLabel *m_foot = nullptr;
};

class Tray : public QObject {
public:
    Tray() {
        m_tray = new QSystemTrayIcon(this);
        m_menu = new QMenu;
        m_tray->setContextMenu(m_menu);
        m_tray->setToolTip(QString::fromUtf8("ask-gateway"));
        connect(m_menu, &QMenu::aboutToShow, this, &Tray::rebuild);
        connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger) {
                const QJsonObject h = askdCall({{"op", "health"}});
                m_tray->showMessage(QString::fromUtf8("ask-gateway"),
                                    h.isEmpty() ? QString::fromUtf8("宿主未运行")
                                                : QString::fromUtf8("运行中 · 队列 %1").arg(h.value("health").toObject().value("queue").toInt()),
                                    QSystemTrayIcon::Information, 2500);
            }
        });
        ensureIconFile(cfgGet("theme", "doubao-light").toString());
        applyTheme();
        rebuild();
        m_tray->show();
        if (cfgGet("chip", true).toBool()) {
            m_chip = new Chip([this](QPoint p) { previewMenu(p); });
            m_chip->show();
        }
        m_tick = new QTimer(this);
        m_tick->setInterval(4000);
        connect(m_tick, &QTimer::timeout, this, [this] { applyTheme(); });
        m_tick->start();

    }

    void previewMenu(const QPoint &at) {
        QTimer::singleShot(0, this, [this, at] {
            rebuild();
            m_menu->popup(at);
            m_menu->raise();
        });
    }

    void openPending() {
        if (m_pending && m_pending->isVisible()) {
            m_pending->raise();
            m_pending->activateWindow();
            m_pending->reload();
            return;
        }
        m_pending = new PendingWin;
        m_pending->show();
    }

    void notify(const QString &s) {
        m_tray->showMessage(QString::fromUtf8("ask-gateway"), s, QSystemTrayIcon::Information, 2500);
    }

private:
    void applyTheme() {
        static QString last;
        const QString t = cfgGet("theme", "doubao-light").toString();
        if (t == last && !m_tray->icon().isNull()) return;
        last = t;
        ensureIconFile(t);
        // 默认与 chatwin 同一档浅色；深色主题仍在，只是不再是默认
        QColor bg = QColor("#ffffff"), fg = QColor("#1f2329"), line = QColor("#e5e9f2"), sel = QColor("#eaf1ff");
        if (t == "graphite") { bg = QColor("#171a21"); fg = QColor("#e7eaf0"); line = QColor("#2b313c"); sel = QColor("#24304a"); }
        if (t == "aurora") { bg = QColor("#141d33"); fg = QColor("#e8eeff"); line = QColor("#2c3d63"); sel = QColor("#22325a"); }
        if (t == "cyber")  { bg = QColor("#0e0f18"); fg = QColor("#ece9ff"); line = QColor("#2a2440"); sel = QColor("#1b1630"); }
        if (t == "paper")  { bg = QColor("#fffdf8"); fg = QColor("#221f1a"); line = QColor("#ddd6c8"); sel = QColor("#ece7db"); }
        qApp->setStyleSheet(QString(
            "QMenu{background:%1;color:%2;border:1px solid %3;border-radius:8px;padding:6px}"
            "QMenu::item{padding:6px 22px 6px 26px;border-radius:6px}"
            "QMenu::item:selected{background:%4;color:%5}"
            "QMenu::item:disabled{color:%6}"
            "QMenu::separator{height:1px;background:%3;margin:5px 10px}"
            "QMenu::right-arrow{width:10px}")
            .arg(bg.name(), fg.name(), line.name(), sel.name(), fg.name(), QColor(fg).lighter(120).name()));
        m_menu->setStyleSheet(qApp->styleSheet());
        // 直接用内置 128px 图缩放到托盘尺寸，比读磁盘上的 hicolor 文件清楚；
        // hicolor 那份仍由 ensureIconFile 写出，供桌面启动器与任务栏取用
        m_tray->setIcon(trayIcon(t));
        if (m_chip) m_chip->update();
    }

    void setTheme(const QString &t) {
        cfgSet("theme", t);
        applyTheme();
        notify(QString::fromUtf8("主题已切换：%1（下一个窗口生效）").arg(t));
    }

    void rebuild() {
        m_menu->clear();
        const QJsonObject h = askdCall({{"op", "health"}});
        const bool up = !h.isEmpty() && h.value("status").toString() == "ok";
        auto *st = m_menu->addAction(up
            ? QString::fromUtf8("● 守护运行中 · 队列 %1").arg(h.value("health").toObject().value("queue").toInt())
            : QString::fromUtf8("○ 守护未运行"));
        st->setEnabled(false);

        // 待答箱：挂起的问题不该悄悄消失。入口是一个窗口，不是一串子菜单——
        // 十张票点十几次才看得完，而且看不出谁已按默认放行了。
        {
            const QJsonObject tk = askdCall({{"op", "tickets"}}, 1200);
            int nDefer = 0, nAuto = 0;
            for (const auto &v : tk.value("pending").toArray()) {
                const QString st = v.toObject().value("state").toString();
                if (st == "deferred") nDefer++;
                else if (st == "auto") nAuto++;
            }
            auto *pin = m_menu->addAction(QString::fromUtf8("待答箱（%1 待答 · %2 已放行）…")
                                              .arg(nDefer).arg(nAuto));
            connect(pin, &QAction::triggered, this, &Tray::openPending);
        }
        m_menu->addSeparator();

        // 权限台账：沉淀下来的「总是」在这里可见、可撤
        {
            QJsonObject pol;
            QFile pf(policyFile());
            if (pf.open(QIODevice::ReadOnly)) { pol = QJsonDocument::fromJson(pf.readAll()).object(); pf.close(); }
            const QJsonObject rules = pol.value("rules").toObject();
            const QJsonArray deny = pol.value("deny").toArray();
            QMenu *pm = m_menu->addMenu(QString::fromUtf8("权限台账（%1）")
                                            .arg(rules.size() + deny.size()));
            if (rules.isEmpty() && deny.isEmpty()) {
                auto *e = pm->addAction(QString::fromUtf8("空（永久记住已停用）"));
                e->setEnabled(false);
            }
            for (auto it = rules.begin(); it != rules.end(); ++it) {
                const QString key = it.key();
                QString label = key.size() > 34 ? key.left(33) + QString::fromUtf8("…") : key;
                QMenu *sm = pm->addMenu(QString::fromUtf8("%1 · 命中 %2 次")
                                            .arg(label).arg(it.value().toObject().value("hits").toInt(0)));
                connect(sm->addAction(QString::fromUtf8("撤销")), &QAction::triggered, this, [this, key] {
                    if (dropPolicyRule(key, false)) notify(QString::fromUtf8("已撤销该授权"));
                });
            }
            for (const auto &v : deny) {
                const QString pat = v.toObject().value("pattern").toString();
                QString label = pat.size() > 34 ? pat.left(33) + QString::fromUtf8("…") : pat;
                QMenu *sm = pm->addMenu(QString::fromUtf8("拒绝：%1").arg(label));
                connect(sm->addAction(QString::fromUtf8("撤销")), &QAction::triggered, this, [this, pat] {
                    if (dropPolicyRule(pat, true)) notify(QString::fromUtf8("已撤销该拒绝规则"));
                });
            }
            if (!rules.isEmpty() || !deny.isEmpty())
                connect(pm->addAction(QString::fromUtf8("打开 policy.json…")), &QAction::triggered, this, [] {
                    QProcess::startDetached(QStringLiteral("xdg-open"), {policyFile()});
                });

            // 本任务备忘录：窗口里点过「本任务内不再问」的条目，在这里可见、可撤。
            // 只活在守护进程内存里，重启即清空——不构成隐藏策略。
            {
                const QJsonObject sl = askdCall({{"op", "session/list"}}, 1200);
                const QJsonArray items = sl.value("items").toArray();
                QMenu *sm2 = m_menu->addMenu(QString::fromUtf8("本任务备忘录（%1）").arg(items.size()));
                if (items.isEmpty()) {
                    auto *e = sm2->addAction(QString::fromUtf8("本任务还没有记住任何决定"));
                    e->setEnabled(false);
                }
                for (const auto &v : items) {
                    const QJsonObject o = v.toObject();
                    const QString k = o.value("key").toString();
                    const QString ses = o.value("session").toString();
                    QString label = k.size() > 34 ? k.left(33) + QString::fromUtf8("…") : k;
                    QMenu *one = sm2->addMenu(QString::fromUtf8("%1%2")
                                                  .arg(label)
                                                  .arg(o.value("reject").toBool(false)
                                                           ? QString::fromUtf8(" · 拒绝") : QString()));
                    connect(one->addAction(QString::fromUtf8("撤销")), &QAction::triggered, this,
                            [this, ses, k] {
                        askdCall({{"op", "session/forget"}, {"session", ses}, {"key", k}}, 1500);
                        notify(QString::fromUtf8("已撤销：下次这个决策点会重新问你"));
                    });
                }
                if (!items.isEmpty()) {
                    auto *hint = sm2->addAction(QString::fromUtf8("askd 重启后自动清空"));
                    hint->setEnabled(false);
                    connect(sm2->addAction(QString::fromUtf8("全部撤销")), &QAction::triggered, this, [this] {
                        askdCall({{"op", "session/forget"}}, 1500);
                        notify(QString::fromUtf8("本任务备忘录已清空"));
                    });
                }
            }

            // 内置守卫：不弹窗的那部分，也要能看见，否则被拦了无从解释
            pm->addSeparator();
            const bool guardOn = pol.contains("builtin_guard")
                                     ? pol.value("builtin_guard").toBool()
                                     : true;
            QAction *ga = pm->addAction(
                guardOn ? QString::fromUtf8("内置守卫：开 · 危险拦截 + 只读放行")
                        : QString::fromUtf8("内置守卫：关（policy.json 已关闭）"));
            connect(ga, &QAction::triggered, this, [guardOn] {
                const QString text = guardOn ? QString::fromUtf8(
                    "不需要人拍板的事，不弹窗。\n\n"
                    "【直接拒绝，--force 也绕不过】\n"
                    "  rm -rf / 、rm -rf /* 、rm -rf ~ 、rm -rf /home/<用户>\n"
                    "  dd ... of=/dev/sdX 、> /dev/sdX 、mkfs.* /dev/...\n"
                    "  chmod -R 777 / 、chown -R ... / 、mv /* /dev/null\n"
                    "  :(){ :|:& };:  、shutdown / reboot / poweroff / systemctl reboot\n\n"
                    "【直接放行】\n"
                    "  read / search / fetch / think，不改动本机\n"
                    "  例外：目标命中 .ssh、.gnupg、.aws、.env、id_rsa、\n"
                    "        *.pem、*.key、/etc/shadow、/etc/sudoers 时仍然弹窗\n\n"
                    "【怎么放开】\n"
                    "  在 policy.json 的 guard_allow 里加具体键（如 exec.rm.rf:/tmp/build），\n"
                    "  或把 builtin_guard 设为 false 整体关闭。\n"
                    "  命中只进审计，不写进你的 rules / deny。")
                    : QString::fromUtf8("内置守卫已在 policy.json 里关闭（builtin_guard=false）。\n"
                                        "删掉这一项或改成 true，重启 askd 后恢复。");
                QMessageBox box;
                box.setWindowTitle(QString::fromUtf8("内置守卫"));
                box.setTextFormat(Qt::PlainText);
                box.setText(text);
                box.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
                box.setStandardButtons(QMessageBox::Ok);
                box.exec();
            });
        }

        connect(m_menu->addAction(QString::fromUtf8("接入方式…")), &QAction::triggered, this, [this] {
            const QString sock = QString::fromUtf8("/run/user/%1/askd.sock").arg(getuid());
            const QString bin = askdBin();
            const QString text = QString::fromUtf8(
                "一、MCP（stdio，给支持 MCP 的 Agent 用）\n"
                "  把这段加进客户端配置：\n\n"
                "  {\n    \"ask-gateway\": {\n      \"command\": \"%1\",\n      \"args\": [\"--mcp\"]\n    }\n  }\n\n"
                "二、Unix socket（本机进程直连，一行 JSON 一问一答）\n"
                "  路径：%2\n\n"
                "三、命令行\n"
                "  echo '{\"headline\":\"要不要继续？\",\"options\":[\"继续\",\"停\"]}' | %1 --send -\n\n"
                "三条通道共用同一个 askd：先到先弹，串行排队。")
                .arg(bin, sock);
            QMessageBox box;
            box.setWindowTitle(QString::fromUtf8("接入方式"));
            box.setTextFormat(Qt::PlainText);
            box.setText(text);
            box.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
            box.setStandardButtons(QMessageBox::Ok);
            box.exec();
        });

        const QString theme = cfgGet("theme", "doubao-light").toString();
        QMenu *tm = m_menu->addMenu(QString::fromUtf8("主题"));
        QActionGroup *tg = new QActionGroup(tm);
        const QStringList themes{"doubao-light", "graphite", "aurora", "cyber", "paper"};
        for (const QString &t : themes) {
            auto *a = tm->addAction(t);
            a->setCheckable(true);
            a->setChecked(t == theme);
            tg->addAction(a);
            connect(a, &QAction::triggered, this, [this, t] { setTheme(t); });
        }

        const QString decor = cfgGet("decor", "integrated").toString();
        QMenu *dm = m_menu->addMenu(QString::fromUtf8("标题栏"));
        QActionGroup *dg = new QActionGroup(dm);
        auto *d1 = dm->addAction(QString::fromUtf8("跟随主题（无系统边框）"));
        auto *d2 = dm->addAction(QString::fromUtf8("系统原生"));
        d1->setCheckable(true); d2->setCheckable(true);
        d1->setChecked(decor != "native"); d2->setChecked(decor == "native");
        dg->addAction(d1); dg->addAction(d2);
        connect(d1, &QAction::triggered, this, [this] { cfgSet("decor", "integrated"); notify(QString::fromUtf8("标题栏：跟随主题")); });
        connect(d2, &QAction::triggered, this, [this] { cfgSet("decor", "native"); notify(QString::fromUtf8("标题栏：系统原生")); });

        auto *rp = m_menu->addAction(QString::fromUtf8("记住窗口位置"));
        rp->setCheckable(true);
        rp->setChecked(cfgGet("remember_position", true).toBool());
        connect(rp, &QAction::triggered, this, [this](bool on) { cfgSet("remember_position", on); });

        auto *ch = m_menu->addAction(QString::fromUtf8("右下角角标"));
        ch->setCheckable(true);
        ch->setChecked(cfgGet("chip", true).toBool());
        connect(ch, &QAction::triggered, this, [this](bool on) {
            cfgSet("chip", on);
            if (on && !m_chip) {
                m_chip = new Chip([this](QPoint p) { previewMenu(p); });
                m_chip->show();
            } else if (!on && m_chip) { m_chip->hide(); }
        });

        auto *reset = m_menu->addAction(QString::fromUtf8("重置窗口位置"));
        connect(reset, &QAction::triggered, this, [this] {
            QJsonObject o = cfgLoad(); o.remove("position"); cfgSave(o);
            notify(QString::fromUtf8("位置已重置，下次居中"));
        });

        m_menu->addSeparator();
        QMenu *autoM = m_menu->addMenu(QString::fromUtf8("开机自启"));
        auto *a1 = autoM->addAction(QString::fromUtf8("守护 askd.service"));
        auto *a2 = autoM->addAction(QString::fromUtf8("托盘 asktray.service"));
        a1->setCheckable(true); a2->setCheckable(true);
        a1->setChecked(serviceEnabled("askd.service"));
        a2->setChecked(serviceEnabled("asktray.service"));
        connect(a1, &QAction::triggered, this, [this](bool on) {
            sysctl(on ? QStringList{"enable", "--now", "askd.service"} : QStringList{"disable", "askd.service"});
            notify(on ? QString::fromUtf8("守护将随登录启动") : QString::fromUtf8("守护自启已关闭"));
        });
        connect(a2, &QAction::triggered, this, [this](bool on) {
            sysctl(on ? QStringList{"enable", "asktray.service"} : QStringList{"disable", "asktray.service"});
            notify(on ? QString::fromUtf8("托盘将随登录启动") : QString::fromUtf8("托盘自启已关闭"));
        });

        m_menu->addSeparator();
        auto *restart = m_menu->addAction(up ? QString::fromUtf8("重启守护") : QString::fromUtf8("启动守护"));
        connect(restart, &QAction::triggered, this, [this] {
            sysctl({"restart", "askd.service"});
            notify(QString::fromUtf8("守护已重启"));
        });
        if (up) {
            auto *stop = m_menu->addAction(QString::fromUtf8("停止守护"));
            connect(stop, &QAction::triggered, this, [this] {
                sysctl({"stop", "askd.service"});
                notify(QString::fromUtf8("守护已停止"));
            });
        }

        auto *log = m_menu->addAction(QString::fromUtf8("最近记录…"));
        connect(log, &QAction::triggered, this, [this] {
            QFile f(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/ask-gateway/answers.jsonl");
            if (!f.open(QIODevice::ReadOnly)) { notify(QString::fromUtf8("暂无留档")); return; }
            const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
            QString body;
            for (int i = qMax(0, lines.size() - 5); i < lines.size(); ++i) {
                const QJsonObject o = QJsonDocument::fromJson(lines[i].toUtf8()).object();
                body += QString::fromUtf8("%1  %2  via=%3  %4\n")
                            .arg(QDateTime::fromSecsSinceEpoch(qint64(o.value("ts").toDouble())).toString("HH:mm:ss"),
                                 o.value("headline").toString().left(28),
                                 o.value("via").toString(),
                                 o.value("choice").toString());
            }
            QMessageBox::information(nullptr, QString::fromUtf8("最近 5 条"), body);
        });

        m_menu->addSeparator();
        auto *quit = m_menu->addAction(QString::fromUtf8("退出托盘"));
        connect(quit, &QAction::triggered, this, [] {
            sysctl({"stop", "asktray.service"});
            QApplication::quit();
        });
    }

    QSystemTrayIcon *m_tray;
    Chip *m_chip = nullptr;
    QPointer<PendingWin> m_pending;
    QMenu *m_menu;
    QTimer *m_tick = nullptr;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("ask-gateway");
    QApplication::setApplicationDisplayName("ask-gateway");
    QApplication::setDesktopFileName("ask-gateway");
    QApplication::setQuitOnLastWindowClosed(false);
    const QStringList args = app.arguments();

    if (args.contains("--status")) {
        QJsonObject h = askdCall({{"op", "health"}});
        printf("%s\n", QJsonDocument(h.isEmpty() ? QJsonObject{{"status", "down"}} : h).toJson(QJsonDocument::Compact).constData());
        return 0;
    }
    if (args.contains("--set-theme")) {
        const QString t = args.value(args.indexOf("--set-theme") + 1);
        if (t.isEmpty()) return 2;
        cfgSet("theme", t);
        printf("theme=%s\n", t.toUtf8().constData());
        return 0;
    }
    if (args.contains("--set-decor")) {
        const QString d = args.value(args.indexOf("--set-decor") + 1);
        cfgSet("decor", d);
        printf("decor=%s\n", d.toUtf8().constData());
        return 0;
    }
    if (args.contains("--remember")) {
        const QString v = args.value(args.indexOf("--remember") + 1);
        cfgSet("remember_position", v != "off" && v != "0" && v != "false");
        printf("remember_position=%d\n", v != "off");
        return 0;
    }
    if (args.contains("--reset-position")) {
        QJsonObject o = cfgLoad(); o.remove("position"); cfgSave(o);
        printf("position reset\n");
        return 0;
    }

    if (args.contains("--pending")) {
        // 单独打开待答箱（调试、截图、脚本用）；不进托盘锁，也不需要托盘存在
        PendingWin *w = new PendingWin;
        w->show();
        QTimer::singleShot(20000, [] { QApplication::quit(); });
        return app.exec();
    }

    if (args.contains("--preview-menu")) {
        Tray *t = new Tray;
        const int xi = args.indexOf("--preview-menu");
        const int x = args.value(xi + 1).toInt();
        const int y = args.value(xi + 2).toInt();
        QTimer::singleShot(300, [t, x, y] { t->previewMenu(QPoint(x, y)); });
        QTimer::singleShot(12000, [] { QApplication::quit(); });
        return app.exec();
    }

    QLockFile lock(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/ask-gateway/asktray.lock");
    if (!lock.tryLock(0)) return 0;
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        qWarning("当前桌面没有系统托盘");
        return 3;
    }
    Tray tray;
    return app.exec();
}
