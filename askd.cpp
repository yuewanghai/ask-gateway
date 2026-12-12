// askd —— ask-gateway 的纯 C++ 宿主（M2）
//
// 一个二进制三种角色，不再依赖 Python：
//   askd --daemon           常驻：QLocalServer + 拉起 askwin + 回传答案
//   askd --mcp              MCP server（stdio 逐行 JSON-RPC），供 CLI 调用
//   askd --ask req.json --out ans.json   一次性调试用
//   askd --health           查宿主状态
//
// 依赖：Qt6 Core / Network / Widgets(经 askwin) ；askwin 为同级可执行文件。
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>
#include <QPointer>
#include <QQueue>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <iostream>
#include <memory>
#include <unistd.h>

static QString g_sock;
static QString g_self;

// 版本与协议声明：宿主注册前读 health 判断能不能对接。
// 版本号只回答"能不能连"，caps 回答"能画什么、能做什么"；
// 宿主拿 proto 与本机的区间取交集，为空就退回自己的兜底渲染。
static const char *kAskdVersion = "0.9.14";
static const int kProtoVersion = 1;
static const char *kProtoMin = "1";
static const char *kProtoMax = "1";

static QString defaultSock() {
    // 跟随 XDG_RUNTIME_DIR：不同桌面/容器里 runtime dir 未必是 /run/user/<uid>，
    // 写死这个路径会让客户端和服务端各连各的。没有该变量时才回落到 uid。
    const QString rt = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!rt.isEmpty()) return rt + QStringLiteral("/askd.sock");
    return QStringLiteral("/run/user/%1/askd.sock").arg(getuid());
}

static QString askwinPath() {
    return QCoreApplication::applicationDirPath() + "/askwin";
}

static QString dumps(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

// ---------- 请求校验 ----------
static QJsonObject badRequest(const QString &why) {
    return {{"status", "error"}, {"code", "bad_request"}, {"error", why}};
}

static bool validateAsk(const QJsonObject &a, QString *why) {
    const QString headline = a.value("headline").toString();
    if (headline.trimmed().isEmpty()) { *why = "headline 必填"; return false; }
    if (headline.size() > 200) { *why = "headline 超过 200 字符"; return false; }
    if (a.value("detail").toString().size() > 4000) { *why = "detail 超过 4000 字符"; return false; }
    // 决策三问：为什么现在需要人、会改变什么、能不能撤回
    if (a.value("why").toString().size() > 300) { *why = "why 超过 300 字符"; return false; }
    if (a.value("impact").toString().size() > 300) { *why = "impact 超过 300 字符"; return false; }
    {
        const QJsonValue rv = a.value("reversible");
        if (!rv.isUndefined() && !rv.isNull()) {
            static const QSet<QString> rvs{"yes", "no", "partial"};
            const QString s = rv.toString();
            if (!rvs.contains(s) && s.size() > 60) { *why = "reversible 只能是 yes/no/partial 或一句说明"; return false; }
        }
    }

    static const QSet<QString> modes{"choice", "confirm", "multi", "text", "mixed"};
    if (!a.value("mode").toString().isEmpty() && !modes.contains(a.value("mode").toString())) {
        *why = "未知 mode: " + a.value("mode").toString(); return false;
    }
    static const QSet<QString> levels{"L0", "L1", "L2", "L3"};
    if (!a.value("level").toString().isEmpty() && !levels.contains(a.value("level").toString())) {
        *why = "未知 level: " + a.value("level").toString(); return false;
    }
    const int to = a.value("timeout_s").toInt(90);
    if (to < 5 || to > 600) { *why = "timeout_s 需在 5–600 秒"; return false; }

    const QJsonArray blocks = a.value("blocks").toArray();
    if (blocks.size() > 12) { *why = "blocks 超过 12 个"; return false; }
    int options = 0, nodes = 0, pickBlocks = 0, wizBlocks = 0;
    // 这些块回传的字段名是按块内序号/标签拼的（rej_1、w_延迟、表单字段名），
    // 两个同类块撞在同一张表单里，勾一个等于勾两个——答案会被悄悄改写。
    QHash<QString, int> uniqBlocks;
    for (const auto &b : blocks) {
        const QJsonObject blk = b.toObject();
        const QString t = blk.value("type").toString();
        options += blk.value("items").toArray().size();
        const QJsonObject ns = blk.value("nodes").toObject();
        nodes += ns.size();
        for (auto it = ns.begin(); it != ns.end(); ++it)
            options += it.value().toObject().value("options").toArray().size();
        if (t == "wizard" && nodes > 20) { *why = "wizard 节点超过 20 个"; return false; }
        if (t == "raw_html") { *why = "raw_html 未启用"; return false; }
        // 选择类块只能有一个：choice_cards / audition 都往同一个「选中的是哪个」里写，
        // 放两个的结果是后点的把先点的清掉、只回传最后一个，而且界面看起来完全正常。
        // 与其让答案被悄悄覆盖，不如直接拒绝，让 agent 拆成两次 ask。
        if (t == "choice_cards" || t == "audition") pickBlocks++;
        if (t == "wizard") wizBlocks++;
        if (t == "assumptions" || t == "weights" || t == "form" || t == "multi_list")
            uniqBlocks[t] += 1;
    }
    for (auto it = uniqBlocks.begin(); it != uniqBlocks.end(); ++it) {
        if (it.value() > 1) {
            *why = QString::fromUtf8("一次只能有一个 %1 块（现在 %2 个）：同类块的回传字段名按块内序号拼，"
                                     "会互相覆盖。要问两件事，请拆成两次 ask。")
                       .arg(it.key()).arg(it.value());
            return false;
        }
    }
    if (pickBlocks > 1) {
        *why = QString::fromUtf8("一次只能有一个选择块（choice_cards / audition 共用一个答案字段），"
                                 "现在有 %1 个。要问两件事，请拆成两次 ask。").arg(pickBlocks);
        return false;
    }
    if (wizBlocks > 1) {
        *why = QString::fromUtf8("一次只能有一个 wizard，现在有 %1 个。级联选择请合并成一层节点树。")
                   .arg(wizBlocks);
        return false;
    }
    // 要人挑东西的模式却没给可挑的东西：窗口会只剩一个备注框，人不知道该点什么。
    {
        const QString md = a.value("mode").toString();
        if ((md == "choice" || md == "multi" || md == "confirm") && blocks.isEmpty()) {
            *why = QString::fromUtf8("mode=%1 但没有 blocks：窗口会空着。%2").arg(md,
                md == "confirm"
                    ? QString::fromUtf8("confirm 请用 choice_cards 给出「确认 / 再改」两项；只是陈述结论就用 mode=mixed。")
                    : QString::fromUtf8("请给出 choice_cards（multi 用 multi_list）；只是要一段话就用 mode=text。"));
            return false;
        }
    }
    if (options > 80) { *why = "选项合计超过 80 个"; return false; }
    if (QJsonDocument(a).toJson(QJsonDocument::Compact).size() > 64 * 1024) {
        *why = "请求体超过 64 KB"; return false;
    }
    return true;
}

// ---------- 审计留档（一行 JSON，永不落 detail 原文） ----------
static QString logPath() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);
    return dir + "/answers.jsonl";
}

static void audit(const QJsonObject &ask, const QJsonObject &ans) {
    QJsonObject row{
        {"ts", double(QDateTime::currentSecsSinceEpoch())},
        {"id", ask.value("id").toString()},
        {"headline", ask.value("headline").toString().left(120)},
        {"level", ask.value("level").toString("L1")},
        {"status", ans.value("status").toString()},
        {"choice", ans.value("choice").toString()},
        {"picks", ans.value("picks").toArray()},
        {"path", ans.value("path").toArray()},
        {"leaf", ans.value("leaf").toString()},
        {"via", ans.value("via").toString()},
        {"source", ask.value("source").toString()},
        {"event", ans.value("event").toString("answer")},
        {"scope", ans.value("scope").toString()},
        {"reject_reason", ans.value("reject_reason").toString().left(300)},
        {"custom_len", ans.value("custom").toString().size()},
        {"edited_len", ans.value("edited").toString().size()},
        {"elapsed_ms", ans.value("elapsed_ms").toDouble()},
        {"queue_ms", ans.value("queue_ms").toDouble()},
    };
    QFile f(logPath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) return;
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    f.write(QJsonDocument(row).toJson(QJsonDocument::Compact) + "\n");
}

// ---------- 票据 / 策略 / 去重 / 空闲 ----------
#include <QCryptographicHash>

// XScreenSaver 最小 ABI（系统没有 scrnsaver.h，但 libXss.so.1 在）
typedef struct { unsigned long window; int state; int kind;
                 unsigned long til_or_since; unsigned long idle;
                 unsigned long eventMask; } XssInfo;
extern "C" {
void       *XOpenDisplay(const char *);
int         XCloseDisplay(void *);
unsigned long XDefaultRootWindow(void *);
int         XScreenSaverQueryExtension(void *, int *, int *);
int         XScreenSaverQueryInfo(void *, unsigned long, XssInfo *);
XssInfo    *XScreenSaverAllocInfo(void);
int         XFree(void *);
}

static QString dataDir() { return QFileInfo(logPath()).absolutePath(); }

// ---- 写盘安全：先原子替换，再对读-改-写区间加跨进程锁 ----
#include <QSaveFile>
static bool writeAtomic(const QString &path, const QByteArray &data, QFileDevice::Permissions perm) {
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(data);
    if (perm != QFileDevice::Permissions()) f.setPermissions(perm);
    return f.commit();
}
// RAII：拿不到锁就直接放行（宁可写丢一次，也不要把 daemon 卡住）
struct FileLock {
    QLockFile lock;
    bool held = false;
    explicit FileLock(const QString &path) : lock(path + ".lock") {
        lock.setStaleLockTime(5000);
        held = lock.tryLock(1500);
    }
    ~FileLock() { if (held) lock.unlock(); }
};
static QString ticketDir() {
    const QString d = dataDir() + "/tickets";
    QDir().mkpath(d);
    return d;
}
static QString policyPath() {
    QString d = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (d.isEmpty()) d = QDir::homePath() + "/.config/ask-gateway";
    QDir().mkpath(d);
    return d + "/policy.json";
}

// 桌面空闲秒数；无线程安全顾虑（每次开一次连接，问一次）
static int idleSeconds() {
    void *d = XOpenDisplay(nullptr);
    if (!d) return 0;
    int sec = 0, ev = 0, er = 0;
    if (XScreenSaverQueryExtension(d, &ev, &er)) {
        XssInfo *info = XScreenSaverAllocInfo();
        if (info) {
            if (XScreenSaverQueryInfo(d, XDefaultRootWindow(d), info))
                sec = int(info->idle / 1000);
            XFree(info);
        }
    }
    XCloseDisplay(d);
    return sec;
}

// 同内容同选项的请求指纹
static QString askHash(const QJsonObject &ask) {
    QJsonObject k{
        {"h", ask.value("headline").toString()},
        {"m", ask.value("mode").toString()},
        {"b", ask.value("blocks").toArray()},
        {"k", ask.value("key").toString()},
    };
    const QByteArray b = QJsonDocument(k).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(b, QCryptographicHash::Sha1).toHex().left(16));
}

// ---- 票据：一个 JSON 一票 ----
static QString newTicketId(const QString &hash) {
    return hash + "-" + QString::number(QDateTime::currentSecsSinceEpoch());
}
static void saveTicket(const QJsonObject &t) {
    const QString id = t.value("id").toString();
    if (id.isEmpty()) return;
    const QString path = ticketDir() + "/" + id + ".json";
    FileLock lk(path);
    writeAtomic(path, QJsonDocument(t).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
}
static QJsonObject loadTicket(const QString &id) {
    QFile f(ticketDir() + "/" + id + ".json");
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
static void dropTicket(const QString &id) {
    QFile::remove(ticketDir() + "/" + id + ".json");
}
static QJsonArray listTickets(const QStringList &states) {
    QJsonArray out;
    QDir d(ticketDir());
    const QStringList files = d.entryList({"*.json"}, QDir::Files, QDir::Time);
    for (const QString &fn : files) {
        QFile f(d.absoluteFilePath(fn));
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QJsonObject t = QJsonDocument::fromJson(f.readAll()).object();
        if (!states.isEmpty() && !states.contains(t.value("state").toString())) continue;
        out.append(QJsonObject{
            {"id", t.value("id").toString()},
            {"state", t.value("state").toString()},
            {"headline", t.value("ask").toObject().value("headline").toString()},
            {"key", t.value("ask").toObject().value("key").toString()},
            {"ts", t.value("ts").toDouble()},
            {"waits", t.value("waits").toDouble()},
            {"source", t.value("source").toString()},
            {"quiet", t.value("quiet").toBool(false)},
            {"auto", t.value("auto").toBool(false)},
            {"level", t.value("ask").toObject().value("level").toString("L1")},
            {"default", t.value("default").toString(
                            t.value("ask").toObject().value("default").toString())},
            {"outcome", t.value("outcome").toObject()},
        });
    }
    return out;
}

// ---- 策略：问过一次就别再问 ----
static QJsonObject readPolicy() {
    QFile f(policyPath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object().value("rules").toObject();
}
static void writePolicyRule(const QString &key, const QJsonObject &answer, bool keepOutcome = true) {
    FileLock lk(policyPath());
    QFile f(policyPath());
    QJsonObject root;
    if (f.open(QIODevice::ReadOnly)) {
        root = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
    }
    QJsonObject rules = root.value("rules").toObject();
    QJsonObject old = rules.value(key).toObject();
    QJsonObject rule{
        {"choice", answer.value("choice").toString()},
        {"picks", answer.value("picks").toArray()},
        {"custom", answer.value("custom").toString()},
        {"ts", double(QDateTime::currentSecsSinceEpoch())},
        {"hits", old.value("hits").toInt(0)},
    };
    // 保留上一次的执行结果，策略才记得住教训
    if (keepOutcome && !old.value("last_outcome").toObject().isEmpty())
        rule["last_outcome"] = old.value("last_outcome");
    rules[key] = rule;
    root["rules"] = rules;
    writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
}
static void dropPolicyRule(const QString &key) {
    FileLock lk(policyPath());
    QFile f(policyPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    f.close();
    QJsonObject rules = root.value("rules").toObject();
    rules.remove(key);
    root["rules"] = rules;
    writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
}

// ---- 拒绝清单：这一类请求永远不弹，连 --force 也绕不过 ----
// 规则语法与 Claude Code 的 allow/deny 同源：整串精确匹配，`*` 作通配（`git push*`）。
static bool keyMatch(const QString &pat, const QString &key) {
    const QString p = pat.trimmed();
    if (p.isEmpty() || key.isEmpty()) return false;
    if (!p.contains('*')) return p == key;
    QRegularExpression re(QRegularExpression::wildcardToRegularExpression(p),
                          QRegularExpression::CaseInsensitiveOption);
    return re.match(key).hasMatch();
}

static QJsonObject readRoot() {
    QFile f(policyPath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

static QJsonArray readDeny() { return readRoot().value("deny").toArray(); }

// 命中即计入 hits（谁拦的、拦过几次要能查），返回命中的那条规则
static QJsonObject denyHit(const QString &key) {
    if (key.isEmpty()) return {};
    const QJsonArray arr = readDeny();
    if (arr.isEmpty()) return {};
    for (int i = 0; i < arr.size(); ++i) {
        QJsonObject r = arr.at(i).toObject();
        if (!keyMatch(r.value("pattern").toString(), key)) continue;
        FileLock lk(policyPath());
        QJsonObject root = readRoot();
        QJsonArray cur = root.value("deny").toArray();
        if (i < cur.size()) {
            QJsonObject r2 = cur.at(i).toObject();
            r2["hits"] = r2.value("hits").toInt(0) + 1;
            r2["last_hit"] = double(QDateTime::currentSecsSinceEpoch());
            cur[i] = r2;
            root["deny"] = cur;
            writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                        QFile::ReadOwner | QFile::WriteOwner);
            return r2;
        }
        return r;
    }
    return {};
}

static bool writeDenyRule(const QString &pattern, const QString &reason) {
    const QString p = pattern.trimmed();
    if (p.isEmpty()) return false;
    FileLock lk(policyPath());
    QJsonObject root = readRoot();
    QJsonArray arr = root.value("deny").toArray();
    QJsonObject rule{{"pattern", p},
                     {"reason", reason.left(300)},
                     {"ts", double(QDateTime::currentSecsSinceEpoch())},
                     {"hits", 0.0}};
    bool replaced = false;
    for (int i = 0; i < arr.size(); ++i) {
        if (arr.at(i).toObject().value("pattern").toString() != p) continue;
        rule["hits"] = arr.at(i).toObject().value("hits").toInt(0);
        arr[i] = rule;
        replaced = true;
        break;
    }
    if (!replaced) arr.append(rule);
    root["deny"] = arr;
    writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

static bool dropDenyRule(const QString &pattern) {
    const QString p = pattern.trimmed();
    FileLock lk(policyPath());
    QJsonObject root = readRoot();
    QJsonArray arr = root.value("deny").toArray(), out;
    bool hit = false;
    for (const auto &v : arr) {
        if (v.toObject().value("pattern").toString() == p) { hit = true; continue; }
        out.append(v);
    }
    if (!hit) return false;
    root["deny"] = out;
    writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
    return true;
}

// ---- 策略命中：精确 key 优先，其次按通配规则 ----
// 以前 policy 只做精确 key 查找，而 proxy 生成的是 `exec.rm.rf:/tmp/build`
// 这种带目标的键，一条规则管不住一类操作。这里按「最具体的 pattern 优先」匹配，
// 让 `exec.rm.rf:/tmp/*` 真正生效。
struct PolicyMatch {
    QString pattern;
    QJsonObject rule;
    bool ok() const { return !pattern.isEmpty(); }
};

static PolicyMatch policyHit(const QString &key) {
    const QJsonObject rules = readPolicy();
    if (rules.contains(key)) return {key, rules.value(key).toObject()};
    PolicyMatch best;
    for (auto it = rules.begin(); it != rules.end(); ++it) {
        if (!keyMatch(it.key(), key)) continue;
        if (it.key().size() > best.pattern.size())
            best = PolicyMatch{it.key(), it.value().toObject()};
    }
    return best;
}

// ---- 内置守卫 ----
// 不在 policy 里的判定：只读的直接放行，已知破坏性的直接拒绝。
// 它比策略更硬——策略是「我上次这么选的」，内置是「这操作本身没有合理场景」，
// 所以 deny 放在策略之前，且连 --force 也绕不过。
// 要放开：policy.json 里 builtin_guard=false 全关，guard_allow 列具体键。

struct Guard {
    enum Kind { None, Allow, Deny };
    Kind kind = None;
    QString rule;
    QString reason;
};

static bool guardEnabled() {
    const QJsonValue v = readRoot().value("builtin_guard");
    if (v.isBool()) return v.toBool();
    const QString env = qEnvironmentVariable("ASK_BUILTIN_GUARD").toLower();
    return !(env == "0" || env == "off" || env == "false");
}

static QStringList guardAllowList() {
    QStringList out;
    for (const auto &v : readRoot().value("guard_allow").toArray())
        out << v.toString();
    return out;
}

static QStringList shellSegments(const QString &cmd) {
    return cmd.split(QRegularExpression(R"((?:\|\||&&|[;|&\n]))"), Qt::SkipEmptyParts);
}

static QStringList shellTokens(const QString &s) {
    return s.split(QRegularExpression(R"(\s+)"), Qt::SkipEmptyParts);
}

static QString baseName(const QString &p) { return p.section('/', -1); }

// 去掉 sudo / env / nohup 等包装、它们的选项，以及 env 的 KEY=VALUE
static QStringList stripWrapper(QStringList tk) {
    while (!tk.isEmpty()) {
        const QString h = baseName(tk[0]);
        if (h == "sudo" || h == "env" || h == "nohup" || h == "command"
            || h == "exec" || h == "builtin" || h == "time") {
            tk.removeFirst();
            while (!tk.isEmpty() && (tk[0].startsWith('-')
                                     || (tk[0].contains('=') && !tk[0].startsWith('/'))))
                tk.removeFirst();
            continue;
        }
        break;
    }
    return tk;
}

// rm -rf / 这类：只有「递归 + 强制 + 目标是根或整个家目录」才算灾难
static bool catastrophicRm(const QString &command) {
    for (const QString &seg : shellSegments(command)) {
        QStringList tk = stripWrapper(shellTokens(seg));
        if (tk.size() < 2 || baseName(tk[0]) != "rm") continue;
        bool rec = false, frc = false;
        QString target;
        for (int i = 1; i < tk.size(); ++i) {
            const QString t = tk[i];
            if (t.startsWith('-')) {
                if (t.contains('r') || t.contains('R')) rec = true;
                if (t.contains('f')) frc = true;
            } else { target = t; break; }
        }
        if (!rec || !frc || target.isEmpty()) continue;
        while (target.size() > 1 && target.endsWith('/')) target.chop(1);
        if (target == "/" || target == "/*" || target == "~" || target == "~/*"
            || target == "$HOME" || target == "$HOME/*" || target == "${HOME}")
            return true;
        static const QRegularExpression rootGlob(R"(^/\*+$)");
        if (rootGlob.match(target).hasMatch()) return true;
        static const QRegularExpression homeOne(R"(^/home/[^/]+$)");
        if (homeOne.match(target).hasMatch()) return true;
    }
    return false;
}

static bool powerOffCommand(const QString &command) {
    static const QSet<QString> off{"shutdown", "reboot", "poweroff", "halt"};
    for (const QString &seg : shellSegments(command)) {
        QStringList tk = stripWrapper(shellTokens(seg));
        if (tk.isEmpty()) continue;
        const QString prog = baseName(tk[0]);
        if (off.contains(prog)) return true;
        if (prog == "systemctl" && tk.size() > 1
            && (tk[1] == "poweroff" || tk[1] == "reboot" || tk[1] == "halt"))
            return true;
    }
    return false;
}

struct DangerPattern { const char *re; const char *rule; const char *reason; };

static const DangerPattern kDangerPatterns[] = {
    {R"(\bdd\b[^\n]*\bof=/dev/(?:sd|nvme|hd|vd|mmcblk|disk))", "guard.block-device",
     "直接写块设备会毁掉整块盘"},
    {R"(\bmkfs(?:\.[a-z0-9]+)?\b[^\n]*/dev/)", "guard.mkfs",
     "格式化分区会清空上面所有数据"},
    {R"(>\s*/dev/(?:sd|nvme|hd|vd|mmcblk))", "guard.block-device-write",
     "把输出重定向到块设备会覆盖分区内容"},
    {R"(\bchmod\s+(?:-R\s+)?(?:777|000)\s+/\s*$)", "guard.chmod-root",
     "把根目录权限改成全开或全关，系统会不可用"},
    {R"(\bchown\s+-R\s+\S+\s+/\s*$)", "guard.chown-root",
     "递归改根目录属主会让系统服务全面失效"},
    {R"(:\(\)\s*\{\s*:\s*\|\s*:\s*&\s*\}\s*;\s*:)", "guard.forkbomb",
     "fork 炸弹会瞬间耗尽进程表"},
    {R"(\bmv\s+/\*?\s+/dev/null\b)", "guard.null-root",
     "把根目录内容移进 /dev/null 会毁掉系统"},
};

// 只在只读放行前用：碰密钥和凭据的，即使只读也要人看一眼
static bool sensitiveTarget(const QString &t) {
    if (t.isEmpty()) return false;
    static const QRegularExpression re(
        R"((?:^|/)\.ssh(?:/|$)|(?:^|/)\.gnupg(?:/|$)|(?:^|/)\.aws(?:/|$))"
        R"(|(?:^|/)\.env(?:\.[\w.-]+)?$)"
        R"(|(?:^|/)id_(?:rsa|ed25519|ecdsa|dsa)$)"
        R"(|\.(?:pem|key|p12|pfx)$)"
        R"(|^/etc/(?:shadow|gshadow|sudoers)$)",
        QRegularExpression::CaseInsensitiveOption);
    return re.match(t).hasMatch();
}

static Guard builtinGuard(const QJsonObject &ask) {
    Guard g;
    if (!guardEnabled()) return g;

    const QString key = ask.value("key").toString();
    const QString cls = ask.value("op_class").toString();
    const QString target = ask.value("target").toString();
    const QString command = ask.value("command").toString();
    const QStringList allow = guardAllowList();
    const auto allowed = [&](const QString &rule) {
        for (const QString &p : allow)
            if (p == rule || keyMatch(p, key)) return true;
        return false;
    };

    if (!command.isEmpty()) {
        for (const auto &d : kDangerPatterns) {
            const QRegularExpression re(QString::fromUtf8(d.re));
            if (!re.match(command).hasMatch()) continue;
            if (allowed(QString::fromUtf8(d.rule))) continue;
            g.kind = Guard::Deny;
            g.rule = QString::fromUtf8(d.rule);
            g.reason = QString::fromUtf8(d.reason);
            return g;
        }
        if (catastrophicRm(command) && !allowed("guard.rm-root")) {
            g.kind = Guard::Deny;
            g.rule = "guard.rm-root";
            g.reason = "递归删除根目录或整个家目录，系统会报废";
            return g;
        }
        if (powerOffCommand(command) && !allowed("guard.poweroff")) {
            g.kind = Guard::Deny;
            g.rule = "guard.poweroff";
            g.reason = "关机 / 重启会中断本机所有正在跑的任务";
            return g;
        }
    }

    if (cls == "readonly" && !sensitiveTarget(target)) {
        g.kind = Guard::Allow;
        g.rule = "guard.readonly";
        g.reason = target.isEmpty() ? "只读且未指定目标，不改动本机"
                                    : "只读操作，不改动本机";
    }
    return g;
}

// ---- 设置：静默时段等 ----
static QString settingsPath() { return QFileInfo(policyPath()).absolutePath() + "/settings.json"; }
static QJsonObject readSettings() {
    QFile f(settingsPath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
static void writeSettings(const QJsonObject &o) {
    FileLock lk(settingsPath());
    writeAtomic(settingsPath(), QJsonDocument(o).toJson(QJsonDocument::Indented),
                QFile::ReadOwner | QFile::WriteOwner);
}
// 当前是否处于静默时段（支持跨零点，如 23:00–08:00）
static bool inQuietHours(const QJsonObject &settings, QString *why = nullptr) {
    const QJsonObject q = settings.value("quiet_hours").toObject();
    const QString from = q.value("from").toString();
    const QString to = q.value("to").toString();
    if (from.isEmpty() || to.isEmpty()) return false;
    auto mins = [](const QString &s) {
        const QStringList p = s.split(':');
        return p.size() == 2 ? p[0].toInt() * 60 + p[1].toInt() : -1;
    };
    const int a = mins(from), b = mins(to);
    if (a < 0 || b < 0) return false;
    const QTime now = QTime::currentTime();
    const int n = now.hour() * 60 + now.minute();
    const bool hit = (a <= b) ? (n >= a && n < b) : (n >= a || n < b);
    if (hit && why) *why = from + "–" + to;
    return hit;
}

// ---- 去重：同指纹 N 分钟内复用答案 ----
static QJsonObject readDedup() {
    QFile f(dataDir() + "/dedup.json");
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
static void writeDedup(const QString &hash, const QJsonObject &answer, int window_s,
                         const QString &key = QString()) {
    FileLock lk(dataDir() + "/dedup.json");
    QJsonObject root = readDedup();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (auto it = root.begin(); it != root.end();) {
        if (now - qint64(it.value().toObject().value("ts").toDouble()) > 86400)
            it = root.erase(it);
        else ++it;
    }
    root[hash] = QJsonObject{{"ts", double(now)}, {"answer", answer},
                             {"window_s", window_s}, {"key", key}};
    writeAtomic(dataDir() + "/dedup.json", QJsonDocument(root).toJson(QJsonDocument::Compact),
                QFile::ReadOwner | QFile::WriteOwner);
}

// ---- 冲突：同一 key 还在待答箱里 ----
static QJsonArray detectConflicts(const QJsonObject &ask) {
    QJsonArray hits;
    const QString key = ask.value("key").toString();
    QStringList want{key};
    for (const auto &v : ask.value("conflicts").toArray()) want << v.toString();
    want.removeAll("");
    if (want.isEmpty()) return hits;
    const QJsonArray pend = listTickets({"deferred"});
    for (const auto &p : pend) {
        const QJsonObject t = p.toObject();
        // 带 default 的票：0.9.2 之前落成 deferred 的那批也算——调用方当时已按兜底继续，
        // 再拿它弹"这次的答案会覆盖它们"，只会训练用户忽略警告。
        if (t.value("auto").toBool(false)) continue;
        const QString k = t.value("key").toString();
        if (!k.isEmpty() && want.contains(k))
            hits.append(QJsonObject{{"key", k}, {"id", t.value("id").toString()},
                                    {"headline", t.value("headline").toString()}});
    }
    return hits;
}

// ---- 票据回收：待答箱里的东西不会自己消失，久了就变成噪音 ----
// 只把过期的标成 expired，不删文件：答案台账要能回溯"当时问过什么"。
static void pruneTickets() {
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const int ttlDays = 7;
    QDir d(ticketDir());
    const QStringList files = d.entryList({"*.json"}, QDir::Files);
    for (const QString &fn : files) {
        QFile f(d.absoluteFilePath(fn));
        if (!f.open(QIODevice::ReadOnly)) continue;
        QJsonObject t = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        const QString st = t.value("state").toString();
        if (st != "deferred" && st != "auto") continue;
        const qint64 ts = qint64(t.value("ts").toDouble());
        if (ts > 0 && now - ts > qint64(ttlDays) * 86400) {
            t["state"] = "expired";
            t["expired_at"] = double(now);
            saveTicket(t);
        }
    }
}

// ---------- 与 askwin 的交互 ----------
static QJsonObject runWindow(const QJsonObject &request, int timeout_s) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) return {{"status", "error"}, {"error", "临时目录失败"}};
    const QString askPath = tmp.path() + "/ask.json";
    const QString ansPath = tmp.path() + "/answer.json";

    QFile f(askPath);
    f.open(QIODevice::WriteOnly);
    f.write(QJsonDocument(request).toJson(QJsonDocument::Indented));
    f.close();

    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    QStringList args{askPath, ansPath, "--timeout", QString::number(qMax(1, timeout_s - 2))};
    if (qgetenv("ASK_SELFTEST") == "1") args << "--selftest";
    const QString shot = qEnvironmentVariable("ASK_SHOT");
    if (!shot.isEmpty()) args << "--shot" << shot;
    if (!qEnvironmentVariable("ASK_SHOT_DELAY_MS").isEmpty())
        args << "--shot-delay" << qEnvironmentVariable("ASK_SHOT_DELAY_MS");
    p.start(askwinPath(), args);
    if (!p.waitForStarted(3000)) return {{"status", "error"}, {"error", "askwin 起不来"}};

    QElapsedTimer t; t.start();
    const bool ok = p.waitForFinished((timeout_s + 5) * 1000);
    if (!ok) { p.kill(); p.waitForFinished(2000); }

    QJsonObject out;
    if (QFile::exists(ansPath)) {
        QFile a(ansPath); a.open(QIODevice::ReadOnly);
        out = QJsonDocument::fromJson(a.readAll()).object();
        out["elapsed_ms"] = double(t.elapsed());
        out["status"] = "ok";
        // 直连路径与守护进程保持一致：unsure 不是一个选择
        if (out.value("unsure").toBool(false)) {
            out["choice"] = "";
            out["picks"] = QJsonArray();
            out["status"] = "unsure";
            out["note"] = QString::fromUtf8("用户说拿不准，这不是选择：别把空 choice 当成同意");
        }
    } else {
        out = {{"status", "timeout"}, {"elapsed_ms", double(t.elapsed())}};
        // default：agent 预设的兜底。以前这个字段只写在 schema 里，没人读，
        // 超时就是一句"没人答"，调用方只能自己再猜一次。
        const QString dflt = request.value("default").toString().trimmed();
        if (!dflt.isEmpty()) {
            out["default"] = dflt;
            out["note"] = QString::fromUtf8("到点没人处理，按 default 继续；这是预设兜底，不是用户的选择");
        }
    }
    return out;
}

// ---------- 守护进程：单窗口串行队列 ----------
struct Job {
    QPointer<QLocalSocket> sock;
    QJsonObject ask;
    int timeout_s = 90;
    QTemporaryDir *tmp = nullptr;
    QProcess *proc = nullptr;
    QTimer *timer = nullptr;
    QElapsedTimer clock;       // 从入队算起
    QElapsedTimer windowClock; // 从窗口真正拉起算起
    QString hash;              // 指纹，用于去重与票据
    QString ticketId;          // 已存在的票据（resume 时复用）
    int waitCount = 0;         // 第几次等
    QJsonObject remote;        // 远程作答（不走窗口）
    bool rendererMode = false; // 这一张卡是交给宿主渲染器画的，没有 askwin 进程
    bool dropped = false;      // forget 掉的任务不再落票据

    // 交互感知：人一旦动过窗口，到期时间就冻结；空闲超过 grace 再恢复。
    QTimer *idleWatch = nullptr;
    bool idleFrozen = false;   // 当前是不是冻结着
    qint64 seenEngagedMs = 0;  // 已经处理过的最后一次交互时间（防止同一次交互反复冻结）
    qint64 idleAnchorMs = 0;   // 空闲计时的起点：最后一次交互或续跑的时刻
    int remainMs = 0;          // 冻结那一刻剩下多少毫秒
    bool finished = false;     // finish 已跑过，迟到的信号一律忽略
    bool callerGone = false;   // 调用方先断了：没人等这个答案了
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);  // 回调里判活，避免用到已释放的 Job
};

class Daemon : public QObject {
    Q_OBJECT
public:
    explicit Daemon(const QString &sock) : m_sock(sock) {}
    bool start() {
        QLocalServer::removeServer(m_sock);
        QDir().mkpath(QFileInfo(m_sock).absolutePath());
        if (!m_server.listen(m_sock)) return false;
        pruneTickets();          // 起一次就清一次：待答箱不该无限长
        QFile::setPermissions(m_sock, QFile::ReadOwner | QFile::WriteOwner);
        connect(&m_server, &QLocalServer::newConnection, this, &Daemon::onConn);
        m_started.start();
        // 渲染器心跳：10 秒一次报文，30 秒没声就认为它没了。
        // 没有这层，宿主崩溃后守护进程会一直往一个死 socket 写卡片，人永远看不到。
        m_rendererWatch = new QTimer(this);
        m_rendererWatch->setInterval(5000);
        connect(m_rendererWatch, &QTimer::timeout, this, [this] {
            if (m_renderer && m_rendererSeen.isValid() && m_rendererSeen.elapsed() > 30000)
                rendererDrop("心跳超时（30s 无报文）");
        });
        m_rendererWatch->start();
        return true;
    }
private slots:
    void onConn() {
        auto *c = m_server.nextPendingConnection();
        if (!c->canReadLine() && !c->waitForReadyRead(2000)) { c->disconnectFromServer(); c->deleteLater(); return; }
        const QJsonObject req = QJsonDocument::fromJson(c->readLine()).object();
        const QString op = req.value("op").toString("ask");

        // 渲染器注册：这条连接要一直挂着，不能回完就断
        if (op == "renderer.hello") { attachRenderer(c, req); return; }
        if (op == "renderer.ping") {              // 兼容不带上下文的裸心跳（一次性连接）
            reply(c, QJsonObject{{"status", "ok"}, {"pong", true},
                                 {"renderer", !m_renderer.isNull()}});
            return;
        }

        // 本任务记住的那些条目，要能被看见、能被撤销。
        // 只存在守护进程内存里，重启即空——这是"先把这轮干完"的边界，别让它变成隐藏策略。
        if (op == "session/list") {
            QJsonArray items;
            for (auto it = m_session.constBegin(); it != m_session.constEnd(); ++it) {
                const QStringList parts = it.key().split("\x1f");
                const QJsonObject v = it.value();
                items.append(QJsonObject{{"session", parts.value(0)},
                                         {"key", parts.value(1)},
                                         {"choice", v.value("choice").toString()},
                                         {"reject", v.value("reject").toBool(false)},
                                         {"reason", v.value("reason").toString()},
                                         {"ts", v.value("ts").toDouble()}});
            }
            reply(c, QJsonObject{{"status", "ok"}, {"count", items.size()}, {"items", items}});
            return;
        }
        if (op == "session/forget") {
            const QString fk = req.value("key").toString();
            const QString fs = req.value("session").toString();
            int n = 0;
            for (auto it = m_session.begin(); it != m_session.end();) {
                const QStringList parts = it.key().split("\x1f");
                const bool hitKey = fk.isEmpty() || parts.value(1) == fk;
                const bool hitSes = fs.isEmpty() || parts.value(0) == fs;
                if (hitKey && hitSes) { it = m_session.erase(it); ++n; } else ++it;
            }
            // 撤销也要摘掉同 key 的去重记录：只清备忘录不清去重，用户看到的是
            // "撤了还被自动答"，会当成撤销没生效。无 key 的提问不进备忘录，不波及。
            int dn = 0;
            {
                FileLock lk(dataDir() + "/dedup.json");
                QJsonObject root = readDedup();
                for (auto it = root.begin(); it != root.end();) {
                    const QString rk = it.value().toObject().value("key").toString();
                    if (!rk.isEmpty() && (fk.isEmpty() || rk == fk)) { it = root.erase(it); ++dn; }
                    else ++it;
                }
                if (dn > 0)
                    writeAtomic(dataDir() + "/dedup.json",
                                QJsonDocument(root).toJson(QJsonDocument::Compact),
                                QFile::ReadOwner | QFile::WriteOwner);
            }
            reply(c, QJsonObject{{"status", "ok"}, {"forgot", n}, {"dedup_forgot", dn},
                                 {"left", m_session.size()}});
            return;
        }

        if (op == "ask") {
            QJsonObject ask0 = req.value("request").toObject();
            QString why;
            if (!validateAsk(ask0, &why)) {
                if (why == "headline 必填")
                    why = "请求未被识别：socket 层需要 {op:ask, request:{...}} 封装，或直接用 askd --send  <文件>";
                reply(c, badRequest(why)); return;
            }
            const bool force = req.value("force").toBool(false);
            if (ask0.value("source").toString().isEmpty() && !req.value("source").toString().isEmpty())
                ask0["source"] = req.value("source").toString();
            const QString key = ask0.value("key").toString();

            // 0) 拒绝清单：这一类请求永远不弹。它不受 force 影响——force 只跳过策略与去重，
            //    是"我偏要再问一次"，不是"我要求绕过我自己设的禁令"。
            if (!key.isEmpty()) {
                const QJsonObject dn = denyHit(key);
                if (!dn.isEmpty()) {
                    QJsonObject o{{"status", "denied"}, {"code", "denied"},
                                  {"pattern", dn.value("pattern").toString()},
                                  {"reason", dn.value("reason").toString()},
                                  {"blocked", true}, {"elapsed_ms", 0.0}, {"queue_ms", 0.0},
                                  {"note", "这条决策点被本地拒绝清单拦下，没有弹窗。"
                                           "换个做法或直接停下；要放开请 askd --undeny <pattern>"}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 0.5) 内置守卫：破坏性命令直接拒绝（force 也绕不过），
            //      只读操作直接放行（force 时仍然弹窗）。
            {
                const Guard g = builtinGuard(ask0);
                if (g.kind == Guard::Deny) {
                    QJsonObject o{{"status", "denied"}, {"code", "guard"},
                                  {"rule", g.rule}, {"reason", g.reason}, {"blocked", true},
                                  {"elapsed_ms", 0.0}, {"queue_ms", 0.0},
                                  {"note", "内置守卫拦下了这条命令，没有弹窗。"
                                           "要放开请改 policy.json 的 guard_allow"}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 1) 策略命中：问过一次就不再问（精确 key 优先，其次按通配规则）
            if (!key.isEmpty() && !force) {
                const PolicyMatch pm = policyHit(key);
                if (pm.ok()) {
                    {
                        FileLock lk(policyPath());
                        QFile pf(policyPath());
                        if (pf.open(QIODevice::ReadOnly)) {
                            QJsonObject root = QJsonDocument::fromJson(pf.readAll()).object();
                            pf.close();
                            QJsonObject rules = root.value("rules").toObject();
                            QJsonObject r2 = rules.value(pm.pattern).toObject();
                            r2["hits"] = r2.value("hits").toInt(0) + 1;
                            rules[pm.pattern] = r2;
                            root["rules"] = rules;
                            writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                                        QFile::ReadOwner | QFile::WriteOwner);
                        }
                    }
                    QJsonObject o{{"status", "ok"}, {"via", "policy"}, {"policy_key", pm.pattern},
                                  {"choice", pm.rule.value("choice").toString()},
                                  {"picks", pm.rule.value("picks").toArray()},
                                  {"custom", pm.rule.value("custom").toString()},
                                  {"unsure", false}, {"elapsed_ms", 0.0}, {"queue_ms", 0.0}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 1.2) 内置守卫：只读放行。放在策略之后——用户显式写下的规则
            //      优先于内置的省事逻辑，否则他想拦某类只读也拦不住。
            if (!force) {
                const Guard g = builtinGuard(ask0);
                if (g.kind == Guard::Allow) {
                    QJsonObject o{{"status", "ok"}, {"via", "guard"}, {"rule", g.rule},
                                  {"reason", g.reason}, {"choice", "allow"},
                                  {"elapsed_ms", 0.0}, {"queue_ms", 0.0}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 1.5) 会话级豁免：只活在本次守护进程里，重启即失效
            if (!key.isEmpty() && !force) {
                const QString sk = ask0.value("session").toString("default") + "\x1f" + key;
                const QJsonObject r = m_session.value(sk);
                if (!r.isEmpty()) {
                    QJsonObject o{{"status", "ok"}, {"via", "session"}, {"policy_key", key},
                                  {"choice", r.value("choice").toString()},
                                  {"picks", r.value("picks").toArray()},
                                  {"custom", r.value("custom").toString()},
                                  {"reject", r.value("reject").toBool(false)},
                                  {"reject_reason", r.value("reason").toString()},
                                  {"event", r.value("reject").toBool(false) ? "reject" : "answer"},
                                  {"scope", "session"}, {"unsure", false},
                                  {"elapsed_ms", 0.0}, {"queue_ms", 0.0}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 2) 去重：同指纹近期答过就复用
            const QString hash = askHash(ask0);
            const int dedupWin = req.value("dedup_window_s").toInt(ask0.value("dedup_window_s").toInt(600));
            if (dedupWin > 0 && !force) {
                const QJsonObject rec = readDedup().value(hash).toObject();
                if (!rec.isEmpty()) {
                    const qint64 age = QDateTime::currentSecsSinceEpoch()
                                       - qint64(rec.value("ts").toDouble());
                    const int win = qMin(dedupWin, rec.value("window_s").toInt(dedupWin));
                    if (age >= 0 && age <= win) {
                        QJsonObject o = rec.value("answer").toObject();
                        o["status"] = "ok";
                        o["via"] = "dedup";
                        o["dedup_age_s"] = double(age);
                        audit(ask0, o);
                        reply(c, o);
                        return;
                    }
                }
            }

            // 3) 同指纹已经在队列里排队或在弹：不再开第二个窗，直接告诉你已问过
            if (!force) {
                if (m_cur && m_cur->hash == hash) {
                    QJsonObject o{{"status", "duplicate"}, {"ticket", m_cur->ticketId},
                                  {"state", "running"}, {"deferred", true}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
                for (Job *q : m_queue) {
                    if (q->hash != hash) continue;
                    QJsonObject o{{"status", "duplicate"}, {"ticket", q->ticketId},
                                  {"state", "queued"}, {"deferred", true}};
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 3.5) 静默时段：只入箱不弹窗
            {
                QString qw;
                const QJsonObject st = readSettings();
                if (!force && inQuietHours(st, &qw) && !req.value("ignore_quiet").toBool(false)) {
                    const QString id = newTicketId(hash);
                    const QString dflt = ask0.value("default").toString().trimmed();
                    QJsonObject t{{"id", id}, {"hash", hash}, {"ask", ask0},
                                  {"key", ask0.value("key").toString()},
                                  {"source", ask0.value("source").toString()},
                                  {"state", "deferred"}, {"quiet", true},
                                  {"answer", QJsonObject{}},
                                  {"ts", double(QDateTime::currentSecsSinceEpoch())},
                                  {"waits", 0.0}};
                    if (!dflt.isEmpty()) { t["default"] = dflt; t["auto"] = true; }
                    saveTicket(t);
                    QJsonObject o{{"status", "timeout"}, {"deferred", true}, {"quiet", true},
                                  {"quiet_range", qw}, {"ticket", id}, {"elapsed_ms", 0.0}};
                    // 静默时段同样要交底：调用方不能因为"没弹窗"就以为用户看过并同意了
                    if (!dflt.isEmpty()) {
                        o["default"] = dflt;
                        o["note"] = QString::fromUtf8("静默时段不弹窗，按 default 继续；这是预设兜底，不是用户的选择");
                    }
                    audit(ask0, o);
                    reply(c, o);
                    return;
                }
            }

            // 4) 冲突：同 key 还躺在待答箱里
            const QJsonArray conflicts = detectConflicts(ask0);
            if (!conflicts.isEmpty()) ask0["conflict"] = conflicts;

            Job *j = new Job;
            j->sock = c;
            j->ask = ask0;
            j->hash = hash;
            j->ticketId = newTicketId(hash);
            j->timeout_s = req.value("timeout_s").toInt(j->ask.value("timeout_s").toInt(90));
            j->clock.start();
            saveTicket(QJsonObject{{"id", j->ticketId}, {"hash", hash}, {"ask", ask0},
                                   {"key", ask0.value("key").toString()},
                                   {"source", ask0.value("source").toString()},
                                   {"state", "pending"}, {"answer", QJsonObject{}},
                                   {"ts", double(QDateTime::currentSecsSinceEpoch())},
                                   {"waits", 0.0}});
            m_queue.enqueue(j);
            pump();
            return;
        }
        // 轻量 op 立即回
        QJsonObject resp;
        if (op == "health") {
            pruneTickets();
            resp = {{"status", "ok"}, {"health", QJsonObject{
                {"pid", double(QCoreApplication::applicationPid())},
                {"uptime_s", double(m_started.elapsed() / 1000)},
                {"queue", m_queue.size()},
                {"busy", m_cur != nullptr},
                {"idle_s", double(idleSeconds())},
                {"deferred", listTickets({"deferred"}).size()},
                {"auto", listTickets({"auto"}).size()},
                {"policy_rules", readPolicy().size()},
                {"deny_rules", readDeny().size()},
                {"guard_on", guardEnabled()},
                {"guard_allow", guardAllowList().size()},
                {"session_rules", m_session.size()},
                {"socket", m_sock},
                {"version", kAskdVersion},
                {"proto", QJsonObject{{"min", kProtoMin}, {"max", kProtoMax},
                                      {"current", kProtoVersion}}},
                {"caps", QJsonArray{"ask", "ticket", "await", "policy", "deny",
                                    "notify", "guard", "pending"}},
                {"renderer", m_rendererInfo},
                {"askwin", askwinPath()},
                {"askwin_exists", QFile::exists(askwinPath())}}}};
        } else if (op == "pending" || op == "tickets") {
            pruneTickets();
            QJsonArray items;
            if (m_cur) items.append(QJsonObject{{"id", m_cur->ticketId},
                                                {"headline", m_cur->ask.value("headline")},
                                                {"state", "running"},
                                                {"ts", double(QDateTime::currentSecsSinceEpoch())}});
            for (Job *j : m_queue) items.append(QJsonObject{{"id", j->ticketId},
                                                            {"headline", j->ask.value("headline")},
                                                            {"state", "queued"},
                                                            {"ts", double(QDateTime::currentSecsSinceEpoch())}});
            for (const auto &t : listTickets({"deferred"})) items.append(t);
            for (const auto &t : listTickets({"auto"})) items.append(t);
            resp = {{"status", "ok"}, {"pending", items}, {"count", items.size()}};
        } else if (op == "ticket") {
            const QJsonObject t = loadTicket(req.value("id").toString());
            resp = t.isEmpty() ? badRequest("票据不存在") : QJsonObject{{"status", "ok"}, {"ticket", t}};
        } else if (op == "forget") {
            const QString id = req.value("id").toString();
            dropTicket(id);
            if (m_cur && m_cur->ticketId == id) {
                m_cur->dropped = true;
                if (m_cur->proc) m_cur->proc->kill();      // 走 onProcDone → finish(dropped)
            }
            for (int i = 0; i < m_queue.size(); ++i) {
                if (m_queue[i]->ticketId != id) continue;
                Job *j = m_queue.takeAt(i);
                delete j;
                break;
            }
            resp = {{"status", "ok"}};
        } else if (op == "revoke") {
            // 反悔：把已经答出去的票据作废，并撤掉它顺手写下的策略规则
            const QString id = req.value("id").toString();
            QJsonObject tk = loadTicket(id);
            if (tk.isEmpty()) { resp = {{"status", "error"}, {"error", "票据不存在"}}; }
            else {
                const QString key = tk.value("key").toString().isEmpty()
                                        ? tk.value("ask").toObject().value("key").toString()
                                        : tk.value("key").toString();
                const QString st0 = tk.value("state").toString();
                tk["state"] = "revoked";
                tk["revoked_at"] = double(QDateTime::currentSecsSinceEpoch());
                saveTicket(tk);
                bool policyDropped = false;
                if (!key.isEmpty() && req.value("keep_policy").toBool() == false) {
                    dropPolicyRule(key);
                    policyDropped = true;
                }
                resp = {{"status", "ok"}, {"ticket", id}, {"from", st0},
                        {"policy_dropped", policyDropped},
                        {"note", "已作废。需要重新征询就再发一次同样的问题。"}};
            }
        } else if (op == "answer") {
            // 直接给待答票据作答（托盘/远程用），不弹窗
            const QString id = req.value("id").toString();
            const QString ev = req.value("event").toString("answer");
            const QString reason = req.value("reject_reason").toString();
            const bool uns = req.value("unsure").toBool(false);
            if (ev == "reject" && reason.trimmed().isEmpty()) {
                reply(c, badRequest("拒绝必须带 reject_reason：agent 要知道下一步怎么改"));
                return;
            }
            QJsonObject t = loadTicket(id);

            // 还在队列里排着：直接拿掉，不必等窗口
            for (int i = 0; i < m_queue.size(); ++i) {
                if (m_queue[i]->ticketId != id) continue;
                Job *j = m_queue.takeAt(i);
                delete j;
                break;
            }
            // 正在弹：记下答案并关窗，由 onProcDone 收尾
            if (m_cur && m_cur->ticketId == id) {
                QJsonObject a{{"choice", uns ? QString() : req.value("choice").toString()},
                              {"picks", uns ? QJsonArray{} : req.value("picks").toArray()},
                              {"custom", req.value("custom").toString()},
                              {"unsure", uns}, {"via", "remote"},
                              {"path", QJsonArray{}}, {"leaf", ""},
                              {"elapsed_ms", double(m_cur->clock.elapsed())},
                              {"queue_ms", 0.0},
                              {"event", ev}, {"reject_reason", reason.left(300)},
                              {"scope", uns ? QString("once") : req.value("scope").toString()},
                              {"remember", req.value("remember").toBool(false)}};
                m_cur->remote = a;
                if (m_cur->proc) m_cur->proc->kill();
                reply(c, QJsonObject{{"status", "ok"}, {"via", "remote"},
                                     {"choice", a.value("choice")}, {"queued", "answering"}});
                return;
            }
            if (t.isEmpty()) { reply(c, badRequest("票据不存在")); return; }
            QJsonObject a{{"status", "ok"},
                          {"choice", uns ? QString() : req.value("choice").toString()},
                          {"picks", uns ? QJsonArray{} : req.value("picks").toArray()},
                          {"custom", req.value("custom").toString()},
                          {"via", "remote"}, {"unsure", uns},
                          {"event", ev}, {"reject_reason", reason.left(300)},
                          {"scope", uns ? QString("once") : req.value("scope").toString()},
                          {"elapsed_ms", 0.0}, {"queue_ms", 0.0}};
            if (uns) {
                // 远程答"拿不准"跟窗口里那条路必须一致：不沉淀、不去重、不给 choice
                a["status"] = "unsure";
                a["note"] = QString::fromUtf8("用户说拿不准，这不是选择：别把空 choice 当成同意");
                t["state"] = "unsure";
                t["answer"] = a;
                saveTicket(t);
                audit(t.value("ask").toObject(), a);
                resp = a;
            } else {
                t["state"] = "answered";
                t["answer"] = a;
                t["answered_ts"] = double(QDateTime::currentSecsSinceEpoch());
                saveTicket(t);
                const QJsonObject ask = t.value("ask").toObject();
                remember(ask, a);
                t["answer"] = a;
                saveTicket(t);
                writeDedup(t.value("hash").toString(), a, 600,
                           t.value("ask").toObject().value("key").toString());
                audit(ask, a);
                resp = a;
            }
        } else if (op == "resume") {
            // 把待答票据重新推进队列
            const QString id = req.value("id").toString();
            QJsonObject t = loadTicket(id);
            if (t.isEmpty()) { reply(c, badRequest("票据不存在")); return; }
            Job *j = new Job;
            j->sock = c;
            j->ask = t.value("ask").toObject();
            j->hash = t.value("hash").toString();
            j->ticketId = id;
            j->waitCount = t.value("waits").toInt(0);
            j->timeout_s = j->ask.value("timeout_s").toInt(90);
            j->clock.start();
            m_queue.enqueue(j);
            pump();
            return;
        } else if (op == "report") {
            // 执行回执：把"答完之后怎么样了"写回票据与策略，策略才记得住教训
            const QString id = req.value("id").toString();
            QJsonObject t = loadTicket(id);
            if (t.isEmpty()) { reply(c, badRequest("票据不存在")); return; }
            const QString st = req.value("status").toString("done");
            static const QSet<QString> okst{"done", "failed", "skipped", "partial"};
            if (!okst.contains(st)) { reply(c, badRequest("status 只能是 done/failed/skipped/partial")); return; }
            QJsonObject outcome{{"status", st}, {"note", req.value("note").toString().left(500)},
                                {"ts", double(QDateTime::currentSecsSinceEpoch())}};
            t["outcome"] = outcome;
            saveTicket(t);
            const QString key = t.value("ask").toObject().value("key").toString();
            if (!key.isEmpty()) {
                FileLock lk(policyPath());
                QFile pf(policyPath());
                if (pf.open(QIODevice::ReadOnly)) {
                    QJsonObject root = QJsonDocument::fromJson(pf.readAll()).object();
                    pf.close();
                    QJsonObject rules = root.value("rules").toObject();
                    if (rules.contains(key)) {
                        QJsonObject r = rules.value(key).toObject();
                        r["last_outcome"] = outcome;
                        rules[key] = r;
                        root["rules"] = rules;
                        writeAtomic(policyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented),
                                    QFile::ReadOwner | QFile::WriteOwner);
                    }
                }
            }
            QJsonObject ev{{"status", "ok"}, {"event", "report"}, {"outcome", outcome}};
            audit(t.value("ask").toObject(), ev);
            resp = QJsonObject{{"status", "ok"}, {"outcome", outcome}};
        } else if (op == "purge") {
            // 票据清理：默认只清已作答/已丢弃且超过 N 天的
            const int days = req.value("older_than_days").toInt(30);
            const qint64 cut = QDateTime::currentSecsSinceEpoch() - qint64(days) * 86400;
            int removed = 0;
            QDir d(ticketDir());
            for (const QString &fn : d.entryList({"*.json"}, QDir::Files)) {
                const QJsonObject tt = loadTicket(fn.left(fn.size() - 5));
                const QString state = tt.value("state").toString();
                const qint64 ts = qint64(tt.value("ts").toDouble());
                if (state != "answered" && state != "deferred" && state != "pending") continue;
                if (state != "answered" && !req.value("force").toBool(false)) continue;
                if (ts > cut) continue;
                QFile::remove(d.absoluteFilePath(fn));
                qInfo().noquote() << "purged" << fn;
                ++removed;
            }
            resp = QJsonObject{{"status", "ok"}, {"removed", removed}, {"older_than_days", days}};
        } else if (op == "quiet") {
            const QString from = req.value("from").toString();
            const QString to = req.value("to").toString();
            QJsonObject st = readSettings();
            if (req.value("clear").toBool()) {
                st.remove("quiet_hours");
                writeSettings(st);
                resp = QJsonObject{{"status", "ok"}, {"quiet_hours", QJsonValue()}};
            } else if (from.isEmpty() && to.isEmpty()) {
                resp = QJsonObject{{"status", "ok"}, {"quiet_hours", st.value("quiet_hours")}};
            } else {
                st["quiet_hours"] = QJsonObject{{"from", from}, {"to", to}};
                writeSettings(st);
                resp = QJsonObject{{"status", "ok"}, {"quiet_hours", st.value("quiet_hours")}};
            }
        } else if (op == "policy.list") {
            resp = {{"status", "ok"}, {"rules", readPolicy()}, {"deny", readDeny()}};
        } else if (op == "deny.list") {
            resp = {{"status", "ok"}, {"deny", readDeny()}};
        } else if (op == "deny.set") {
            const QString pat = req.value("pattern").toString();
            if (pat.trimmed().isEmpty()) { reply(c, badRequest("pattern 必填")); return; }
            const bool ok = writeDenyRule(pat, req.value("reason").toString());
            resp = QJsonObject{{"status", ok ? "ok" : "error"}, {"deny", readDeny()}};
        } else if (op == "deny.del") {
            const bool hit = dropDenyRule(req.value("pattern").toString());
            resp = QJsonObject{{"status", "ok"}, {"removed", hit}, {"deny", readDeny()}};
        } else if (op == "policy.set") {
            writePolicyRule(req.value("key").toString(), req.value("answer").toObject());
            resp = {{"status", "ok"}};
        } else if (op == "policy.del") {
            dropPolicyRule(req.value("key").toString());
            resp = {{"status", "ok"}};
        } else {
            resp = {{"status", "error"}, {"error", "unknown op " + op}};
        }
        reply(c, resp);
    }

    void onProcDone(int, QProcess::ExitStatus) {
        Job *j = m_cur;
        if (!j) return;
        QJsonObject out;
        const QString ansPath = j->tmp->path() + "/answer.json";
        if (!j->remote.isEmpty()) {
            out = j->remote;
            out["status"] = "ok";
        } else if (QFile::exists(ansPath)) {
            QFile a(ansPath); a.open(QIODevice::ReadOnly);
            out = QJsonDocument::fromJson(a.readAll()).object();
            out["status"] = "ok";
        } else {
            out = {{"status", "timeout"}};
        }
        out["elapsed_ms"] = double(j->windowClock.elapsed());
        out["queue_ms"] = double(j->clock.elapsed() - j->windowClock.elapsed());
        finish(j, out);
    }

    void onTimeout() {
        Job *j = m_cur;
        if (!j) return;
        if (j->rendererMode && j->timer) rendererSend(QJsonObject{{"event", "close"}, {"ticket", j->ticketId}});
        if (j->proc) { j->proc->kill(); }
        QJsonObject o{{"status", "timeout"}, {"elapsed_ms", double(j->clock.elapsed())}};
        // 窗卡死被 kill 也是"没人答"，兜底得跟正常超时一致，否则同一条规则两条路两个结果
        const QString dflt = j->ask.value("default").toString().trimmed();
        if (!dflt.isEmpty()) {
            o["default"] = dflt;
            o["note"] = QString::fromUtf8("窗口没正常结束，按 default 继续；这是预设兜底，不是用户的选择");
        }
        finish(j, o);
    }
private:
    // 按作用域沉淀，三种力度各不相同：
    //   once    什么都不留，下次还问
    //   session 只记在内存里，守护进程重启即忘（"先把这轮干完"）
    //   always  落盘：正面答复写策略，拒绝写拒绝清单（"以后别这么干"）
    void remember(const QJsonObject &ask, QJsonObject &a) {
        if (a.value("unsure").toBool(false) || a.value("status").toString() == "unsure") {
            // 兜底：unsure 不进会话、不进策略。用户没做的决定，不能替他记住。
            a["scope"] = "once";
            return;
        }
        const QString key = ask.value("key").toString();
        const bool rejected = a.value("event").toString() == "reject";
        QString scope = a.value("scope").toString();
        if (scope.isEmpty()) scope = a.value("remember").toBool(false) ? "always" : "once";
        if (scope != "always" && scope != "session") scope = "once";
        if (key.isEmpty()) scope = "once";      // 没有决策点标识，就无从沉淀
        // 永久记住已停用：窗口里不再产生 policy/deny 规则。
        // 老调用方传 always 不报错，但它只在本任务里有效，并明确告诉它这件事。
        bool downgraded = false;
        if (scope == "always") { scope = "session"; downgraded = true; }
        a["scope"] = scope;
        if (downgraded)
            a["note"] = "永久记住已停用：这条按『本任务内不再问』处理，没有写入 policy。"
                        "要长期生效请改 Baozi 的权限配置。";
        if (scope == "once") return;

        if (scope == "session") {
            m_session[ask.value("session").toString("default") + "\x1f" + key] = QJsonObject{
                {"choice", a.value("choice").toString()},
                {"picks", a.value("picks").toArray()},
                {"custom", a.value("custom").toString()},
                {"reject", rejected},
                {"reason", a.value("reject_reason").toString().left(300)},
                {"ts", double(QDateTime::currentSecsSinceEpoch())}};
            a["session_saved"] = key;
            return;
        }
        if (rejected) {
            writeDenyRule(key, a.value("reject_reason").toString());
            a["deny_saved"] = key;
        } else {
            writePolicyRule(key, a);
            a["policy_saved"] = key;
        }
    }

    // ---------- 渲染器：宿主自己画卡，引擎只出数据 ----------
    // 协议见 docs/RENDERER.md。宿主只回"原始选择"，作用域、去重、审计全留在这里。
    static QJsonArray supportedCaps() {
        return QJsonArray{"choice_cards", "multi_list", "form", "split", "scorecard",
                          "timeline", "weights", "assumptions", "diff", "compare",
                          "wizard", "table", "image", "code", "html", "markdown"};
    }

    void rendererSend(const QJsonObject &o) {
        if (!m_renderer || m_renderer->state() != QLocalSocket::ConnectedState) return;
        m_renderer->write((dumps(o) + "\n").toUtf8());
        m_renderer->flush();
    }

    void attachRenderer(QLocalSocket *c, const QJsonObject &hello) {
        // 版本声明两种写法都收：单个 proto（旧文档写法）或 proto_min/proto_max 区间
        int cmin = hello.value("proto_min").toInt(0);
        int cmax = hello.value("proto_max").toInt(0);
        if (cmin <= 0 && cmax <= 0) {
            const int p = hello.value("proto").toInt(0);
            cmin = cmax = p;
        }
        if (cmin <= 0 || cmax <= 0) {
            reply(c, badRequest("renderer.hello 需要 proto 或 proto_min/proto_max"));
            return;
        }
        if (cmax < kProtoVersion || cmin > kProtoVersion) {
            // 区间不交就拒绝注册：让宿主退回自己的兜底，好过用错版本画出一张错卡
            reply(c, QJsonObject{{"status", "error"}, {"code", "proto"},
                                 {"askd_proto", QJsonObject{{"min", kProtoMin}, {"max", kProtoMax},
                                                            {"current", kProtoVersion}}},
                                 {"note", QString::fromUtf8("协议区间没有交集，宿主应改用自身兜底渲染")}});
            return;
        }
        qInfo().noquote() << "RENDERER hello" << hello.value("client").toString()
                          << "c=" << quintptr(c) << "primary=" << quintptr(m_renderer.data());
        if (m_renderer) {
            // 单渲染器：先来的占着 primary，后来的被拒。两个宿主同时画同一张卡只会让人更迷惑。
            reply(c, QJsonObject{{"status", "busy"},
                                 {"holder", m_rendererInfo.value("client").toString()}});
            return;
        }

        QJsonArray caps;
        const QJsonArray want = hello.value("caps").toArray();
        const QJsonArray mine = supportedCaps();
        for (const auto &v : want) {
            const QString s = v.toString();
            if (mine.contains(s)) caps.append(s);
        }
        m_renderer = c;
        m_rendererInfo = QJsonObject{{"client", hello.value("client").toString("unknown")},
                                     {"version", hello.value("version").toString()},
                                     {"pid", hello.value("pid").toInt(0)},
                                     {"proto", kProtoVersion},
                                     {"visible", hello.value("visible").toBool(true)},
                                     {"caps", caps}};
        m_rendererSeen.start();
        c->write((dumps(QJsonObject{{"status", "ok"}, {"role", "primary"},
                                    {"proto", kProtoVersion}, {"caps", caps},
                                    {"askd_version", kAskdVersion},
                                    {"askd_caps", mine}}) + "\n").toUtf8());
        c->flush();
        qInfo().noquote() << "RENDERER 注册" << m_rendererInfo.value("client").toString()
                          << m_rendererInfo.value("version").toString()
                          << "caps=" << caps.size();

        connect(c, &QLocalSocket::readyRead, this, [this, c] {
            while (c->canReadLine()) {
                const QJsonObject m = QJsonDocument::fromJson(c->readLine()).object();
                m_rendererSeen.restart();
                const QString o = m.value("op").toString();
                if (o == "renderer.ping") {
                    c->write((dumps(QJsonObject{{"status", "ok"}, {"pong", true}}) + "\n").toUtf8());
                    c->flush();
                } else if (o == "renderer.answer") {
                    applyRendererAnswer(m);
                } else if (o == "renderer.cancel") {
                    applyRendererCancel(m);
                } else if (o == "renderer.bye") {
                    rendererDrop("宿主主动注销");
                }
            }
        });
        connect(c, &QLocalSocket::disconnected, this, [this, c] {
            if (m_renderer == c) rendererDrop("连接断开");
        });
    }

    void rendererDrop(const QString &why) {
        if (!m_renderer) return;
        auto *s = m_renderer.data();
        m_renderer = nullptr;
        m_rendererInfo = QJsonObject();
        qWarning().noquote() << "RENDERER 注销：" << why << "c=" << quintptr(s);
        s->disconnect(this);
        s->disconnectFromServer();
        s->deleteLater();
        // 宿主崩在答题中：这张卡人根本没看到。按文档口径作废票据并回 renderer_lost，
        // 让模型知道"没问到人"，而不是给一个看起来像超时的结果。
        if (m_cur && m_cur->rendererMode && !m_cur->finished) {
            m_cur->dropped = true;
            finish(m_cur, QJsonObject{{"status", "error"}, {"code", "renderer_lost"},
                                      {"note", QString::fromUtf8("渲染器断开，卡片没有画出来；"
                                                                 "这不是用户拒答，要问就重新问一次")},
                                      {"elapsed_ms", double(m_cur->clock.elapsed())}});
        }
    }

    void applyRendererCancel(const QJsonObject &m) {
        if (!m_cur || m_cur->finished || !m_cur->rendererMode) return;
        const QString tk = m.value("ticket").toString(m.value("id").toString());
        if (!tk.isEmpty() && tk != m_cur->ticketId) return;
        // 关掉卡片 ≠ 作答：不算同意也不算拒绝，票转待答箱，人还能从托盘补答
        if (m_cur->timer) { m_cur->timer->stop(); }
        QJsonObject o{{"status", "timeout"}, {"elapsed_ms", double(m_cur->clock.elapsed())}};
        o["note"] = QString::fromUtf8("用户在宿主里关掉了卡片（%1），没有作答；票已转待答箱")
                        .arg(m.value("reason").toString("dismiss"));
        finish(m_cur, o);
    }

    void applyRendererAnswer(const QJsonObject &m) {
        if (!m_cur || m_cur->finished || !m_cur->rendererMode) return;
        const QString tk = m.value("ticket").toString(m.value("id").toString());
        if (!tk.isEmpty() && tk != m_cur->ticketId) return;   // 过期或他人的回答，丢掉
        // 宿主只回原始选择；作用域、去重、票据、审计都在 finish 里统一处理
        const QJsonObject raw = m.value("raw").toObject(m);
        const bool uns = raw.value("unsure").toBool(false);
        const QString ev = raw.value("event").toString("answer");
        QJsonObject a{{"status", "ok"},
                      {"choice", uns ? QString() : raw.value("choice").toString()},
                      {"picks", uns ? QJsonArray{} : raw.value("picks").toArray()},
                      {"custom", raw.value("custom").toString()},
                      {"values", raw.value("values").toObject()},
                      {"unsure", uns}, {"via", "renderer"},
                      {"path", QJsonArray{}}, {"leaf", ""},
                      {"elapsed_ms", double(m_cur->windowClock.elapsed())},
                      {"queue_ms", double(m_cur->clock.elapsed() - m_cur->windowClock.elapsed())},
                      {"event", ev},
                      {"reject_reason", raw.value("reject_reason").toString().left(300)},
                      {"scope", uns ? QString("once") : raw.value("scope").toString()},
                      {"remember", raw.value("remember").toBool(false)}};
        if (m_cur->timer) { m_cur->timer->stop(); m_cur->timer->deleteLater(); m_cur->timer = nullptr; }
        finish(m_cur, a);
    }


    void reply(QLocalSocket *c, const QJsonObject &resp) {
        if (!c) return;
        c->write((dumps(resp) + "\n").toUtf8());
        c->flush();
        QTimer::singleShot(0, c, &QLocalSocket::disconnectFromServer);
        QTimer::singleShot(1500, c, &QLocalSocket::deleteLater);
    }

    void finish(Job *j, const QJsonObject &resp0) {
        QJsonObject resp = resp0;
        QString status = resp.value("status").toString();
        const QString key = j->ask.value("key").toString();
        j->finished = true;
        if (j->alive) *j->alive = false;      // 之后再来的断开信号一律忽略
        if (j->idleWatch) { j->idleWatch->stop(); j->idleWatch->deleteLater(); j->idleWatch = nullptr; }
        if (j->tmp) {                        // 收尾时把 done 写进状态，窗口据此知道自己该退了
            QFile sf(j->tmp->path() + "/state.json");
            if (sf.open(QIODevice::WriteOnly)) {
                sf.write(QJsonDocument(QJsonObject{{"paused", false}, {"remain_ms", 0.0},
                                                   {"total_ms", double(j->timeout_s * 1000)},
                                                   {"ts_ms", double(QDateTime::currentMSecsSinceEpoch())},
                                                   {"done", true}}).toJson(QJsonDocument::Compact));
                sf.close();
            }
        }

        if (j->dropped) {
            audit(j->ask, resp);
            if (j->timer) { j->timer->stop(); j->timer->deleteLater(); }
            if (j->proc) { j->proc->deleteLater(); }
            reply(j->sock.data(), resp);
            if (j->tmp) { delete j->tmp; j->tmp = nullptr; }
            m_cur = nullptr;
            delete j;
            pump();
            return;
        }

        if (resp.value("unsure").toBool(false)) {
            // 「我不确定，你去查」不是一个答案，也不是一条规则。
            // 以前它走 status=ok 那条路：写进去重表、被 remember() 沉淀成会话选择，
            // 下一次同 key 直接回一个用户没做过的选择——最糟的一类错误，看起来像他答了。
            resp["choice"] = "";
            resp["picks"] = QJsonArray();
            resp["status"] = status = "unsure";
            resp["scope"] = "once";
            resp["note"] = QString::fromUtf8("用户说拿不准，这不是选择：别把空 choice 当成同意，"
                                             "自己查证后再问，或者只在你能确认的范围内继续");
            QJsonObject t{{"id", j->ticketId}, {"hash", j->hash}, {"ask", j->ask},
                          {"state", "unsure"}, {"answer", resp},
                          {"ts", double(QDateTime::currentSecsSinceEpoch())},
                          {"waits", double(j->waitCount + 1)}};
            saveTicket(t);
            audit(j->ask, resp);
            if (j->timer) { j->timer->stop(); j->timer->deleteLater(); }
            if (j->proc) { j->proc->deleteLater(); }
            reply(j->sock.data(), resp);
            if (j->tmp) { delete j->tmp; j->tmp = nullptr; }
            m_cur = nullptr;
            delete j;
            pump();
            return;
        }

        if (status == "ok") {
            // 答完了：票据落成 answered，进去重表，必要时沉淀策略
            QJsonObject t{{"id", j->ticketId}, {"hash", j->hash}, {"ask", j->ask},
                          {"state", "answered"}, {"answer", resp},
                          {"ts", double(QDateTime::currentSecsSinceEpoch())},
                          {"waits", double(j->waitCount + 1)}};
            saveTicket(t);
            writeDedup(j->hash, resp, 600, j->ask.value("key").toString());
            remember(j->ask, resp);
            if (!key.isEmpty()) {
                // 同一 key 的旧待答票作废，避免答完还挂着
                for (const auto &p : listTickets({"deferred"})) {
                    if (p.toObject().value("key").toString() == key)
                        dropTicket(p.toObject().value("id").toString());
                }
            }
        } else {
            // 没答上：转待答箱，别丢。但带 default 的超时是另一回事——
            // 调用方已经按兜底继续了，这张票再算"待答"只会让下次同 key 提问弹冲突警告。
            // 调用方先断了（callerGone）则连"待答"都不成立：没有人在等，答案无处可去。
            const QString dflt = j->ask.value("default").toString().trimmed();
            QJsonObject t{{"id", j->ticketId}, {"hash", j->hash}, {"ask", j->ask},
                          {"state", j->callerGone ? "expired" : (dflt.isEmpty() ? "deferred" : "auto")},
                          {"answer", QJsonObject{}},
                          {"ts", double(QDateTime::currentSecsSinceEpoch())},
                          {"waits", double(j->waitCount + 1)}};
            if (!dflt.isEmpty()) t["default"] = dflt;
            saveTicket(t);
            if (j->callerGone) {
                resp["status"] = "caller_gone";
                resp["note"] = QString::fromUtf8("调用方已经先不等了，窗口随即关闭；这既不是用户拒绝，也不该当成超时兜底——要接着做就重新问一次");
            } else {
                resp["ticket"] = j->ticketId;
                resp["deferred"] = dflt.isEmpty();
                if (!dflt.isEmpty()) resp["auto"] = true;
            }
        }

        audit(j->ask, resp);
        if (j->timer) { j->timer->stop(); j->timer->deleteLater(); }
        if (j->proc) { j->proc->deleteLater(); }
        reply(j->sock.data(), resp);
        if (j->tmp) { delete j->tmp; j->tmp = nullptr; }
        m_cur = nullptr;
        delete j;
        pump();
    }

    void pump() {
        if (m_cur || m_queue.isEmpty()) return;
        Job *j = m_queue.dequeue();
        m_cur = j;
        j->tmp = new QTemporaryDir;
        const QString askPath = j->tmp->path() + "/ask.json";
        QFile f(askPath);
        f.open(QIODevice::WriteOnly);
        f.write(QJsonDocument(j->ask).toJson(QJsonDocument::Indented));
        f.close();

        // 空闲感知：人明显不在（>180s 无输入）就别死等，20 秒内收摊进待答箱
        const int idle = idleSeconds();
        int eff = j->timeout_s;
        if (idle >= 180 && qEnvironmentVariableIsEmpty("ASK_IGNORE_IDLE")) eff = qMin(j->timeout_s, 20);
        j->timeout_s = eff;

        // 宿主注册了渲染器：卡片交给它画，不拉起 askwin。
        // 超时、票据、去重、策略全部复用同一套逻辑，区别只在"谁画这张卡"。
        if (m_renderer && m_renderer->state() == QLocalSocket::ConnectedState) {
            j->rendererMode = true;
            j->windowClock.start();
            rendererSend(QJsonObject{{"event", "ask"}, {"ticket", j->ticketId},
                                     {"proto", kProtoVersion},
                                     {"deadline_ms", double(j->timeout_s * 1000)},
                                     {"payload", j->ask},
                                     {"meta", QJsonObject{{"source", "askd"}}}});
            j->timer = new QTimer(this);
            j->timer->setSingleShot(true);
            connect(j->timer, &QTimer::timeout, this, &Daemon::onTimeout);
            j->timer->start((j->timeout_s + 3) * 1000);
            if (auto *s = j->sock.data()) {
                auto alive = j->alive;
                connect(s, &QLocalSocket::disconnected, this, [this, j, alive] {
                    if (!*alive || j->finished) return;
                    j->callerGone = true;
                    rendererSend(QJsonObject{{"event", "close"}, {"ticket", j->ticketId}});
                    if (j->timer) j->timer->stop();
                    finish(j, QJsonObject{{"status", "timeout"}});
                });
            }
            return;
        }

        QStringList args{askPath, j->tmp->path() + "/answer.json", "--timeout", QString::number(qMax(1, j->timeout_s - 2))};
        if (qgetenv("ASK_SELFTEST") == "1") args << "--selftest";
        const QString shot = qEnvironmentVariable("ASK_SHOT");
        if (!shot.isEmpty()) args << "--shot" << shot;
        if (!qEnvironmentVariable("ASK_SHOT_DELAY_MS").isEmpty())
            args << "--shot-delay" << qEnvironmentVariable("ASK_SHOT_DELAY_MS");

        j->proc = new QProcess(this);
        j->proc->setProcessChannelMode(QProcess::MergedChannels);
        connect(j->proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, &Daemon::onProcDone);
        connect(j->proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) onProcDone(0, QProcess::CrashExit);
        });
        j->windowClock.start();
        j->proc->start(askwinPath(), args);

        j->timer = new QTimer(this);
        j->timer->setSingleShot(true);
        connect(j->timer, &QTimer::timeout, this, &Daemon::onTimeout);
        j->timer->start((j->timeout_s + 3) * 1000);

        // 权威状态落盘：窗口只照着这份文件画进度条，不自己算 deadline。
        // 只在跃迁时写（起、冻结、恢复、结束），不逐帧写盘。
        const QString statePath = j->tmp->path() + "/state.json";
        const QString engagedPath = j->tmp->path() + "/engaged";
        auto publishState = [j, statePath] {
            QJsonObject st{{"paused", j->idleFrozen},
                           {"remain_ms", double(j->idleFrozen ? j->remainMs : j->timer->remainingTime())},
                           {"total_ms", double(j->timeout_s * 1000)},
                           {"ts_ms", double(QDateTime::currentMSecsSinceEpoch())},
                           {"done", j->finished}};
            QFile sf(statePath);
            if (sf.open(QIODevice::WriteOnly)) { sf.write(QJsonDocument(st).toJson(QJsonDocument::Compact)); sf.close(); }
        };
        publishState();

        // 交互感知：窗口被人点过/敲过就 touch engaged。冻结不用等"超时前"，而是当场停表；
        // 停表之后仍要有人兜底——空闲超过 grace 就按剩余量续跑，不是重新计满。
        const int graceS = j->ask.value("idle_grace_s").toInt(
            qEnvironmentVariableIntValue("ASK_IDLE_GRACE_S") > 0
                ? qEnvironmentVariableIntValue("ASK_IDLE_GRACE_S") : 180);
        j->idleWatch = new QTimer(this);
        j->idleWatch->setInterval(500);
        connect(j->idleWatch, &QTimer::timeout, this, [j, engagedPath, graceS, publishState] {
            if (j->finished || !j->timer) return;
            QFileInfo fi(engagedPath);
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            // 只在"出现了新的交互"时才动状态：同一份 engaged 文件反复被看到不算新交互，
            // 否则续跑之后立刻又被冻结，表永远走不动。
            const qint64 mt = fi.exists() ? fi.lastModified().toMSecsSinceEpoch() : 0;
            if (mt > j->seenEngagedMs) {
                j->seenEngagedMs = mt;
                j->idleAnchorMs = mt;
                if (!j->idleFrozen) {
                    j->remainMs = qMax(1, j->timer->remainingTime());
                    j->timer->stop();
                    j->idleFrozen = true;
                    publishState();
                    qInfo().noquote() << "ENGAGED 人已经在看/在填，冻结到期时间，剩" << j->remainMs << "ms";
                }
            } else if (j->idleFrozen && now - j->idleAnchorMs >= qint64(graceS) * 1000) {
                j->idleFrozen = false;
                j->timer->start(qMax(1, j->remainMs));
                publishState();
                qInfo().noquote() << "IDLE_RESUME 空闲" << graceS << "秒无操作，按剩余" << j->remainMs << "ms 继续";
            }
        });
        j->idleWatch->start();

        // 窗口不得超过等待者：调用方的 socket 一断（上游工具调用先放弃、进程被收），
        // 就把窗口收掉。否则会留下一个"答了也没人收"的僵尸窗口。
        if (auto *s = j->sock.data()) {
            auto alive = j->alive;
            connect(s, &QLocalSocket::disconnected, this, [this, j, alive] {
                if (!*alive) return;
                if (j->finished || !j->proc) return;
                j->callerGone = true;
                qWarning().noquote() << "CALLER_GONE 调用方不再等这个答案，收掉窗口";
                j->proc->kill();               // 走 onProcDone → finish
            });
        }
    }

    QString m_sock;
    QLocalServer m_server;
    QElapsedTimer m_started;
    QQueue<Job *> m_queue;
    Job *m_cur = nullptr;
    QHash<QString, QJsonObject> m_session;   // 会话级授权，进程内有效

    // 渲染器：宿主（Baozi 之类）注册之后，卡片交给宿主自己的窗口画，
    // 不再拉起 askwin。这是"一个引擎、多种外观"，不是第二套实现。
    QPointer<QLocalSocket> m_renderer;
    QJsonObject m_rendererInfo;   // client / version / caps / proto
    QElapsedTimer m_rendererSeen; // 最近一次收到渲染器报文
    QTimer *m_rendererWatch = nullptr;
};

// ---------- MCP（stdio） ----------
static QJsonObject callDaemon(const QJsonObject &payload, int wait_s) {
    auto send = [&](QJsonObject &resp) -> bool {
        QLocalSocket s;
        s.connectToServer(g_sock);
        if (!s.waitForConnected(1500)) return false;
        s.write((dumps(payload) + "\n").toUtf8());
        s.flush();
        if (!s.waitForReadyRead(wait_s * 1000)) return false;
        resp = QJsonDocument::fromJson(s.readAll()).object();
        return true;
    };
    QJsonObject r;
    if (send(r)) return r;
    // 宿主没起：拉起来再试一次
    QProcess::startDetached(g_self, {"--daemon"});
    for (int i = 0; i < 30; ++i) {
        QThread::msleep(100);
        if (send(r)) return r;
    }
    return {{"status", "error"}, {"error", "askd 起不来"}};
}

// ---------- 追问闭环：挂起的题被人答了，怎么把答案接回来 ----------
// 只轮询票据，不重开窗。用户是在待答箱/托盘里答的，窗口不该再弹一次。
static QJsonObject awaitTicketAnswer(const QString &id, int timeout_s) {
    if (id.isEmpty())
        return {{"status", "error"}, {"error", "缺票据 id"}};
    QElapsedTimer t; t.start();
    bool seen = false;
    while (t.elapsed() < qint64(qMax(1, timeout_s)) * 1000) {
        const QJsonObject r = callDaemon({{"op", "ticket"}, {"id", id}}, 5);
        const QJsonObject tk = r.value("ticket").toObject();
        if (!tk.isEmpty()) {
            seen = true;
            const QString st = tk.value("state").toString();
            QJsonObject ans = tk.value("answer").toObject();
            if (st == "answered" || st == "unsure") {
                if (ans.value("status").toString().isEmpty())
                    ans["status"] = (st == "unsure" ? "unsure" : "ok");
                ans["via"] = "pending";
                ans["ticket"] = id;
                ans["waited_ms"] = double(t.elapsed());
                if (ans.value("elapsed_ms").toDouble(0) <= 0)
                    ans["elapsed_ms"] = double(t.elapsed());   // 从这次调用的角度，等待就是耗时
                return ans;
            }
            if (st == "revoked" || st == "expired" || st == "forgotten") {
                return {{"status", "gone"}, {"ticket", id}, {"state", st},
                        {"note", QString::fromUtf8("这张票据已经作废/过期，用户没有作答。别把它当成同意，"
                                                   "要接着做就重新问一次")}};
            }
        }
        QThread::msleep(400);
    }
    return {{"status", "timeout"}, {"ticket", id}, {"waited_ms", double(t.elapsed())},
            {"note", seen ? QString::fromUtf8("等满了还没人回答；票据还在待答箱里，可以稍后再 await 一次")
                          : QString::fromUtf8("没找到这张票据：id 错了，或者已经被清理")}};
}

// --send/--ask 共用：发一条 ask 给守护，按需在超时后继续等票据被回答
static int sendDaemonAsk(QJsonObject reqObj, int linger_s) {
    const int wait_s = reqObj.value("timeout_s").toInt(
                           reqObj.value("request").toObject().value("timeout_s").toInt(90)) + 10;
    QLocalSocket s;
    s.connectToServer(g_sock);
    if (!s.waitForConnected(2000)) {
        std::cerr << "askd 未运行：" << g_sock.toStdString() << std::endl;
        return 4;
    }
    s.write((dumps(reqObj) + "\n").toUtf8());
    s.flush();
    QElapsedTimer t; t.start();
    QJsonObject r;
    while (t.elapsed() < wait_s * 1000) {
        if (s.canReadLine()) {
            r = QJsonDocument::fromJson(s.readLine()).object();
            break;
        }
        if (!s.waitForReadyRead(500) && s.state() == QLocalSocket::UnconnectedState) break;
    }
    if (r.isEmpty()) { std::cerr << "等待超时" << std::endl; return 3; }

    // 窗口到点没答，但调用方愿意继续等：人可能在待答箱里补答
    const QString st0 = r.value("status").toString();
    if (linger_s > 0 && (st0 == "timeout" || st0 == "duplicate")
        && r.contains("ticket") && !r.value("auto").toBool(false)) {
        QJsonObject a = awaitTicketAnswer(r.value("ticket").toString(), linger_s);
        a["initial"] = st0;
        for (const char *k : {"default", "quiet", "quiet_range"})
            if (r.contains(QString::fromLatin1(k)) && !a.contains(QString::fromLatin1(k)))
                a.insert(QString::fromLatin1(k), r.value(QString::fromLatin1(k)));
        r = a;
    }
    std::cout << dumps(r).toUtf8().constData() << std::endl;
    const QString st = r.value("status").toString();
    if (st == "ok") return 0;
    if (st == "denied") return 5;
    if (st == "timeout" || st == "duplicate" || st == "gone") return 3;
    return 2;
}

static QJsonObject toolSchemas() {
    QJsonArray tools;
    auto add = [&](const QString &name, const QString &desc, QJsonObject schema) {
        tools.append(QJsonObject{{"name", name}, {"description", desc}, {"inputSchema", schema}});
    };
    // 权限/提权不归 Ask：Ask 只用来问"要做什么、选哪个"，授权一律走 Baozi 的权限卡。
    // 两边混在一张卡里，用户会以为自己已经批了管理员权限，实际只是选了个选项。
    add("ask", "【硬规则】只要你的回复准备以「你想选哪个」「你更倾向哪个」「告诉我我就……」这类要用户回话的句子收尾，就必须改用本工具，不要在正文里问——正文问句在 ACP 客户端里只会变成一段文字，用户得自己组织一句话回你。把需要人拍板的事交由用户决定，两条都成立就该用：答案会改变你下一步做什么；答案只有用户知道。它不只管文件和方案——用户说「想出去旅游但没定去哪」，就该问他几天、预算、想安静还是想热闹，用 choice_cards 或 form 收窄方向，而不是自己在正文里罗列一串问题让他手打回复。反过来，用户已经点明要什么、或你能查能算的，别开窗。在 ACP 桌面客户端里尤其如此：你内置的提问在那里只会变成纯文本，输入框就在用户眼前，正文里写「选项 A/B/C」只会逼他自己编号——这时候先搜到本工具再调用它。权限、提权、sudo/管理员密码这类授权不要用本工具问——那是 Baozi 权限卡的事，问了也换不来权限。向用户弹结构化提问并等待作答；超时进待答箱并返回 status=timeout + ticket。status=denied 表示被本地拒绝清单拦下，别再问。status=unsure 表示用户点了「我不确定，你去查」：这不是一个选择，choice 为空，别把空值当成同意——自己查证后再问或缩小范围。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{
            {"headline", QJsonObject{{"type", "string"}}},
            {"detail", QJsonObject{{"type", "string"}}},
            {"why", QJsonObject{{"type", "string"}, {"description", "为什么现在需要人来定（一句话，≤300 字）"}}},
            {"impact", QJsonObject{{"type", "string"}, {"description", "答应之后会改变什么（一句话，≤300 字）"}}},
            {"reversible", QJsonObject{{"type", "string"}, {"description", "yes / no / partial，或一句说明"}}},
            {"opinion", QJsonObject{{"type", "string"}, {"description", "你自己的看法，一句话（≤200 字），会单独成行显示在 detail 下面。有话就说，别塞进 detail 里当背景"}}},
            {"stance", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"lean","recommend","against","neutral"}}, {"description", "opinion 的倾向，只影响配色和前缀用词：lean/我倾向于、recommend/我建议、against/我不建议、neutral/看不出明显优劣"}}},
            {"confidence", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"low","mid","high"}}, {"description", "对 opinion 的把握，用三点表示；不确定就用 low，别虚高"}}},
            {"session", QJsonObject{{"type", "string"}, {"description", "会话标识；带它才能用「本次会话内别再问」这一档"}}},
            {"mode", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"choice","confirm","multi","text","mixed"}},
                {"description", "text 模式：这次要的是一段话，备注框会升成主输入位（更高、必填提示）；留空时按 mixed 处理"}}},
            {"blocks", QJsonObject{{"type", "array"},
                {"description", "渲染块。choice_cards 的每个选项可带 color(#RRGGBB)、thumb(图片路径)、preview(内联大预览)；块级 layout 取 \"row\" 横排或 \"split\" 左列表右预览。preview 形如 {type:\"html\"|\"svg\"|\"markdown\"|\"image\"|\"code\"|\"table\"|\"diff\", text?, path?, url?, height?}——几套界面/方案让人挑，用 layout:\"split\" 每项塞一段 HTML 预览；要画流程图把 mermaid 先转成 SVG 塞 type:\"svg\"（Ask 内不跑脚本）。其余块：table、diff、multi_list、evidence、image、compare、code、html、markdown、form，以及 scorecard / audition。scorecard 形如 {type:\"scorecard\", columns:[\"A\",\"B\"], rows:[{name,values:[320,210],unit:\"ms\",better:\"lower\"|\"higher\"}], source}——多方案逐项对比，末列对首列自动算差值；source 必填，写不出出处就别编，模型会标「无出处」。audition 形如 {type:\"audition\", script:\"各条共用的同一句话\", tracks:[{id,label,path,note}]}——用于挑音色/口播稿读法，音轨必须念同一句文本，否则比的不是音色；支持 wav/mp3/ogg/flac，单条 ≤9MB、≤6 条。另有两个专门用来讲「凭什么这么推荐」的块：assumptions 形如 {type:\"assumptions\", title?, items:[{text:\"只有一路音频输入\", risk:\"两路同时来会互相抢占\"}]}——把方案成立所依赖的前提逐条写出来，每条配一句「不成立会怎样」，最多三条，别写显而易见的废话；weights 形如 {type:\"weights\", ref:0, title?}——ref 指同一个请求里第几个 scorecard（从 0 数），把它变成一组滑条让用户自己调权重，实时算加权总分并标出首选，不重复录入数据；scorecard 里的行必须是数字才能参与加权，文字行自动跳过，可加权的行少于两行时不渲染。还有 timeline 形如 {type:\"timeline\", title?, items:[{at:\"周六 02:00\", title, state:\"done\"|\"now\"|\"todo\", dur, note}]}——讲执行顺序、哪一步会停机、哪一步不能回滚；state 只认这三种，写别的当 todo。scorecard 会自动判支配：某列在所有可比指标上都不优于另一列时，列头标「各项不优」、表尾给一句结论，所以 better 要写全，不写既没有方向也判不了支配。assumptions 的每条前提都能被用户逐条否掉，回传 values 里的 rej_1 / rej_2（从 1 数，勾上为 true）；要让人知道哪些选项依赖哪条前提，在 choice_cards 的选项上写 needs:[1,2]（前提序号），依赖的前提被否掉时那张卡会标灰，但不会拦着点。multi_list 支持 max（如 2）：超出上限当场拒绝并提示，回传的 picks 按点击先后排序。weights 的每一行都必须有 better（lower/higher）：方向不明就没法归一化，那几行会被排除并当场点名，别自己猜方向。块组合有硬约束：choice_cards 与 audition 合计只能有一个、wizard 只能有一个、assumptions / weights / form / multi_list 各只能有一个——它们共用同一个答案字段或按块内序号拼字段名（rej_1、w_行名、表单字段名），放两个会互相覆盖，要问两件事请拆成两次 ask。wizard 形如 {type:\"wizard\", root:\"type\", nodes:{\"type\":{q:\"要加在哪\",options:[{id:\"icon\",label:\"只改图标\",consequence:\"不动布局\",next:\"style\"}]},\"style\":{q:\"改哪一部分\",options:[{id:\"light\",label:\"只调浅色\",consequence:\"夜间维持原样\"}]}}}——只用于「选项依赖前一步」的级联选择，节点按 next 连成一条链，叶子不带 next；路径会以 path/leaf 回传。如果选项之间没有依赖，用 choice_cards 就够，别把简单选择包装成向导"},
                {"items", QJsonObject{{"type", "object"}}}}},
            {"level", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"L0","L1","L2","L3"}}}},
            {"timeout_s", QJsonObject{{"type", "integer"}}},
            {"linger_s", QJsonObject{{"type", "integer"},
                {"description", "窗口到点没人答时，这次调用再等多久（秒）。等人从待答箱里补答，答到就把答案当结果返回（via=pending）；等满才回 status=timeout + ticket。默认 0，即到点就返回。你问的是一个需要人来定的事，又想在同一轮里拿到答案时用它，别超过你能接受的一轮时长"}}},
            {"default", QJsonObject{{"type", "string"},
                {"description", "超时兜底：到点没人答时按这个继续。窗口里会明写「没人回答就按『X』继续」，回传 status=timeout + default 字段——这不是用户的回答，别当成用户选的"}}},
            {"idle_grace_s", QJsonObject{{"type", "integer"},
                {"description", "窗口进度条冻结后，多久无操作就恢复计时（秒），默认 180。人点过窗口就停表，停表期间不会超时；这条是停表后的兜底，别设得太小"}}},
            {"theme", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"doubao-light","aurora","cyber","paper","dark"}},
                {"description", "配色，默认 doubao-light（浅色）"}}},
            {"key", QJsonObject{{"type", "string"}, {"description", "决策点标识。带它才会出现「仅这一次 / 本任务内不再问」这一档；永久记住已停用，window 里不再产生 policy 规则。它必须是稳定的（同一个决策点每次都一样），否则记住等于白记"}}},
            {"conflicts", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}}},
            {"dedup_window_s", QJsonObject{{"type", "integer"}, {"description", "同指纹复用答案的窗口，默认 600，0 关闭"}}},
            {"rememberable", QJsonObject{{"type", "boolean"}, {"description", "默认 true。设 false 会收掉「本任务内不再问」这一档——一次性判断（选方案、比方案）就该一次一答，别给人一个记住了也没用的开关"}}},
            {"force", QJsonObject{{"type", "boolean"}, {"description", "跳过策略与去重，强制弹窗"}}},
            {"allow_unsure", QJsonObject{{"type", "boolean"},
                {"description", "默认 true。设 false 会收掉「我不确定」按钮——只在你确实能替用户查清楚时这么做"}}}}},
        {"required", QJsonArray{"headline"}}});
    add("notify", "只喊人不提问。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{{"text", QJsonObject{{"type", "string"}}}}},
        {"required", QJsonArray{"text"}}});
    add("tickets", "列出待答票据（含队列中与已挂起的）。", QJsonObject{{"type", "object"}, {"properties", QJsonObject{}}});
    add("pending", "列出待答问题（tickets 的别名）。", QJsonObject{{"type", "object"}, {"properties", QJsonObject{}}});
    add("answer_ticket", "给已挂起的票据直接作答，不弹窗。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{
            {"id", QJsonObject{{"type", "string"}}},
            {"choice", QJsonObject{{"type", "string"}}},
            {"custom", QJsonObject{{"type", "string"}}},
            {"event", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"answer","reject"}}}},
            {"unsure", QJsonObject{{"type", "boolean"}, {"description", "代理用户回一句「拿不准」：不沉淀、不去重，回传 status=unsure"}}},
            {"reject_reason", QJsonObject{{"type", "string"}, {"description", "event=reject 时必填"}}},
            {"scope", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"once","session","always"}}}},
            {"remember", QJsonObject{{"type", "boolean"}}}}},
        {"required", QJsonArray{"id"}}});
    add("await_ticket", "等一张待答票据被回答（只轮询，不重开窗）。用户可能在待答箱里补答：status=ok 就是答案本身（via=pending）；status=unsure 表示他拿不准，不是同意；status=gone 表示票已作废/过期，别当成同意；status=timeout 表示等满了还没答，票还在箱里。拿到 status=timeout + ticket 之后应该 await 它，否则那个问题就等于没问。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{
            {"id", QJsonObject{{"type", "string"}}},
            {"timeout_s", QJsonObject{{"type", "integer"}, {"description", "最多等多少秒，默认 600"}}}}},
        {"required", QJsonArray{"id"}}});
    add("deny", "查看 / 添加 / 删除本地拒绝清单：命中的决策点永远不弹窗，force 也绕不过。pattern 支持 * 通配。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{
            {"action", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"list","add","del"}}}},
            {"pattern", QJsonObject{{"type", "string"}}},
            {"reason", QJsonObject{{"type", "string"}}}}}});
    add("policy", "查看或删除自动化决策规则。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{{"action", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"list","del"}}}},
                                   {"key", QJsonObject{{"type", "string"}}}}}});
    add("health", "宿主健康状态（含空闲秒数、挂起数、策略条数）。", QJsonObject{{"type", "object"}, {"properties", QJsonObject{}}});
    return QJsonObject{{"tools", tools}};
}

static QJsonObject toolCall(const QJsonObject &params) {
    const QString name = params.value("name").toString();
    const QJsonObject a = params.value("arguments").toObject();
    QJsonObject out;
    if (name == "ask") {
        QString why;
        if (!validateAsk(a, &why)) return {{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", dumps(badRequest(why))}}}},
                                           {"isError", true}};
        out = callDaemon({{"op", "ask"}, {"timeout_s", a.value("timeout_s").toInt(90)}, {"request", a},
                         {"force", a.value("force").toBool(false)},
                         {"dedup_window_s", a.value("dedup_window_s").toInt(600)}},
                         a.value("timeout_s").toInt(90) + 5);
        // 窗口到点没答，但这次调用愿意继续等：人在待答箱里补答，答案照样回到这一轮
        const int linger = a.value("linger_s").toInt(0);
        if (linger > 0 && out.value("deferred").toBool(false) && !out.value("auto").toBool(false)
            && out.contains("ticket")) {
            QJsonObject a2 = awaitTicketAnswer(out.value("ticket").toString(), linger);
            a2["initial"] = out.value("status").toString();
            out = a2;
        }
    } else if (name == "await_ticket") {
        out = awaitTicketAnswer(a.value("id").toString(), a.value("timeout_s").toInt(600));
    } else if (name == "health") {
        out = callDaemon({{"op", "health"}}, 5);
    } else if (name == "tickets" || name == "pending") {
        out = callDaemon({{"op", "tickets"}}, 5);
    } else if (name == "answer_ticket") {
        out = callDaemon({{"op", "answer"}, {"id", a.value("id").toString()},
                          {"choice", a.value("choice").toString()},
                          {"custom", a.value("custom").toString()},
                          {"event", a.value("event").toString("answer")},
                          {"reject_reason", a.value("reject_reason").toString()},
                          {"scope", a.value("scope").toString()},
                          {"remember", a.value("remember").toBool(false)}}, 5);
    } else if (name == "deny") {
        const QString act = a.value("action").toString("list");
        if (act == "add")
            out = callDaemon({{"op", "deny.set"}, {"pattern", a.value("pattern").toString()},
                              {"reason", a.value("reason").toString()}}, 5);
        else if (act == "del")
            out = callDaemon({{"op", "deny.del"}, {"pattern", a.value("pattern").toString()}}, 5);
        else
            out = callDaemon({{"op", "deny.list"}}, 5);
    } else if (name == "policy") {
        const QString act = a.value("action").toString("list");
        out = act == "del" ? callDaemon({{"op", "policy.del"}, {"key", a.value("key").toString()}}, 5)
                           : callDaemon({{"op", "policy.list"}}, 5);
    } else if (name == "notify") {
        const QString wav = QCoreApplication::applicationDirPath() + "/../notify/voices/need_you.wav";
        QProcess::startDetached("pw-play", {wav});
        out = {{"status", "ok"}};
    } else {
        out = {{"status", "error"}, {"error", "unknown tool " + name}};
    }
    return QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", dumps(out)}}}},
                       {"isError", out.value("status").toString() == "error"}};
}

static int runMcp() {
    QTextStream in(stdin), out(stdout);
    for (QString line; in.readLineInto(&line);) {
        if (line.trimmed().isEmpty()) continue;
        const QJsonObject msg = QJsonDocument::fromJson(line.toUtf8()).object();
        const QString method = msg.value("method").toString();
        const QJsonValue id = msg.value("id");
        if (method.startsWith("notifications/")) continue;

        QJsonObject resp{{"jsonrpc", "2.0"}, {"id", id}};
        if (method == "initialize") {
            resp["result"] = QJsonObject{
                {"protocolVersion", "2024-11-05"},
                {"capabilities", QJsonObject{{"tools", QJsonObject{}}}},
                {"serverInfo", QJsonObject{{"name", "ask-gateway"}, {"version", "0.4"}}}};
        } else if (method == "tools/list") {
            resp["result"] = toolSchemas();
        } else if (method == "tools/call") {
            resp["result"] = toolCall(msg.value("params").toObject());
        } else if (method == "ping") {
            resp["result"] = QJsonObject{};
        } else {
            resp["error"] = QJsonObject{{"code", -32601}, {"message", "method not found: " + method}};
        }
        out << dumps(resp) << '\n';
        out.flush();
    }
    return 0;
}

#include "askd.moc"


// 读请求体：文件直接读；"-" 只读到第一个完整 JSON 对象就返回，
// 不再等 stdin EOF —— 避免上游把管道开着（如 cat req; sleep N | ...）时把自己挂死。
static QByteArray readReqBody(const QString &arg, bool *ok) {
    *ok = true;
    if (arg != "-") { QFile f(arg); if (!f.open(QIODevice::ReadOnly)) { *ok = false; return {}; } return f.readAll(); }
    QByteArray raw;
    while (raw.size() < 65536) {
        fd_set rf; FD_ZERO(&rf); FD_SET(0, &rf);
        struct timeval tv{3, 0};
        const int n = select(1, &rf, nullptr, nullptr, &tv);
        if (n <= 0) break;                       // 3 秒没有新行就收手
        std::string line;
        if (!std::getline(std::cin, line)) break;
        raw += QByteArray(line.c_str()) + "\n";
        QJsonParseError err{};
        if (QJsonDocument::fromJson(raw, &err).isObject()) break;
    }
    if (raw.isEmpty()) *ok = false;
    return raw;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("ask-gateway");
    g_self = QCoreApplication::applicationFilePath();
    QStringList args = app.arguments();
    g_sock = qEnvironmentVariable("ASKD_SOCK", defaultSock());

    if (args.contains("--health")) {
        const QJsonObject r = callDaemon({{"op", "health"}}, 5);
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        return r.value("status").toString() == "ok" ? 0 : 1;
    }
    if (args.contains("--mcp")) return runMcp();

    if (args.contains("--send")) {
        // 0.9.10 起 CLI 形态降级为兜底：仅当调用方显式声明来源时才接受。
        // 目的不是安全边界，而是让「在 shell 里顺手调 askd」不再是默认路径——
        // 模型看到文档里没有这个写法，就会走 MCP 工具通道。
        if (qEnvironmentVariableIsEmpty("ASK_ORIGIN")) {
            std::cerr << "{\"status\":\"error\",\"code\":\"no_origin\",\"error\":\"CLI 形态仅作兜底："
                         "宿主支持 MCP 时请调用 ask 工具；确实要用命令行，设置 ASK_ORIGIN=cli\"}"
                      << std::endl;
            return 6;
        }
        const QString req = args.value(args.indexOf("--send") + 1);
        bool ok = false;
        const QByteArray raw = readReqBody(req, &ok);
        if (!ok) { std::cerr << "读不到请求体" << std::endl; return 2; }
        QJsonObject reqObj = QJsonDocument::fromJson(raw).object();
        // 裸请求（没有 op 字段）也接受：统一包成 {op:ask, request:{...}}
        if (!reqObj.contains("op")) {
            QJsonObject inner = reqObj;
            reqObj = QJsonObject{{"op", "ask"}, {"request", inner}};
            if (inner.contains("timeout_s")) reqObj["timeout_s"] = inner.value("timeout_s");
        }
        if (args.contains("--force")) reqObj["force"] = true;
        if (args.contains("--no-dedup")) reqObj["dedup_window_s"] = 0;
        int linger = 0;
        if (args.contains("--linger")) {
            bool lok = false;
            const int v = args.value(args.indexOf("--linger") + 1).toInt(&lok);
            if (lok && v > 0) linger = v;
        }
        return sendDaemonAsk(reqObj, linger);
    }

    if (args.contains("--ask")) {
        const QString req = args.value(args.indexOf("--ask") + 1);
        bool ok = false;
        const QByteArray raw = readReqBody(req, &ok);
        if (!ok) { std::cout << dumps(badRequest("读不到请求体")).toUtf8().constData() << std::endl; return 2; }
        const QJsonObject askObj = QJsonDocument::fromJson(raw).object();
        QString why;
        if (!validateAsk(askObj, &why)) { std::cout << dumps(badRequest(why)).toUtf8().constData() << std::endl; return 2; }
        // 带 --linger 的直连要改成走守护：只有守护会开票，没票就没法在超时后接着等
        {
            int linger = 0;
            if (args.contains("--linger")) {
                bool lok = false;
                const int v = args.value(args.indexOf("--linger") + 1).toInt(&lok);
                if (lok && v > 0) linger = v;
            }
            if (linger > 0) {
                QJsonObject reqObj{{"op", "ask"}, {"request", askObj},
                                   {"timeout_s", askObj.value("timeout_s").toInt(90)}};
                if (args.contains("--force")) reqObj["force"] = true;
                return sendDaemonAsk(reqObj, linger);
            }
        }
        // 拒绝清单在直连模式下同样生效
        const QJsonObject dn = denyHit(askObj.value("key").toString());
        if (!dn.isEmpty()) {
            QJsonObject o{{"status", "denied"}, {"code", "denied"},
                          {"pattern", dn.value("pattern").toString()},
                          {"reason", dn.value("reason").toString()}, {"blocked", true}};
            audit(askObj, o);
            std::cout << dumps(o).toUtf8().constData() << std::endl;
            return 5;
        }
        // 直连模式同样要过内置守卫：否则"谁都没法弹窗"的时候，恰恰是最该拦住的那条命令
        // 会从这条旁路问到用户面前。这里只拦 Deny，不套用只读放行——直连是显式要求出窗。
        {
            const Guard g = builtinGuard(askObj);
            if (g.kind == Guard::Deny) {
                QJsonObject o{{"status", "denied"}, {"code", "guard"},
                              {"rule", g.rule}, {"reason", g.reason}, {"blocked", true},
                              {"note", "内置守卫拦下了这条命令，没有弹窗"}};
                audit(askObj, o);
                std::cout << dumps(o).toUtf8().constData() << std::endl;
                return 5;
            }
        }
        QJsonObject r = runWindow(askObj, askObj.value("timeout_s").toInt(90));
        audit(askObj, r);
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        return r.value("status").toString() == "ok" ? 0 : 3;
    }

    // ---- 票据与策略的 CLI 入口 ----
    auto emitRc = [](const QJsonObject &r) {
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        return r.value("status").toString() == "error" ? 1 : 0;
    };
    if (args.contains("--tickets")) {
        return emitRc(callDaemon({{"op", "tickets"}}, 5));
    }
    if (args.contains("--sessions")) {
        return emitRc(callDaemon({{"op", "session/list"}}, 5));
    }
    if (args.contains("--forget")) {
        const int i = args.indexOf("--forget");
        const QString k = args.value(i + 1);
        QJsonObject q{{"op", "session/forget"}};
        if (!k.isEmpty() && !k.startsWith("--")) q["key"] = k;
        if (args.contains("--session")) q["session"] = args.value(args.indexOf("--session") + 1);
        return emitRc(callDaemon(q, 5));
    }
    if (args.contains("--answer")) {
        const int i = args.indexOf("--answer");
        const QString id = args.value(i + 1);
        QString choice = args.value(i + 2);
        if (choice.startsWith("--")) choice.clear();   // 后面直接跟了开关时，别把开关当选项
        if (id.isEmpty()) { std::cerr << "用法：askd --answer <票据id> [choice] [--reject 理由] [--unsure] [--scope once|session|always] [--remember]" << std::endl; return 2; }
        QString ev = "answer", reason;
        if (args.contains("--reject")) { ev = "reject"; reason = args.value(args.indexOf("--reject") + 1); }
        QString scope = args.contains("--remember") ? "always" : "once";
        if (args.contains("--scope")) {
            const QString v = args.value(args.indexOf("--scope") + 1);
            if (v == "once" || v == "session" || v == "always") scope = v;
        }
        return emitRc(callDaemon({{"op", "answer"}, {"id", id}, {"choice", choice},
                                {"event", ev}, {"reject_reason", reason}, {"scope", scope},
                                {"unsure", args.contains("--unsure")},
                                {"remember", args.contains("--remember")}}, 5));
    }
    if (args.contains("--resume")) {
        const QString id = args.value(args.indexOf("--resume") + 1);
        if (id.isEmpty()) { std::cerr << "用法：askd --resume <票据id>" << std::endl; return 2; }
        return emitRc(callDaemon({{"op", "resume"}, {"id", id}}, 600));
    }
    if (args.contains("--await")) {
        const int i = args.indexOf("--await");
        const QString id = args.value(i + 1);
        if (id.isEmpty() || id.startsWith("--")) {
            std::cerr << "用法：askd --await <票据id> [--timeout 秒]" << std::endl;
            return 2;
        }
        int tmo = 600;
        if (args.contains("--timeout")) {
            bool okn = false;
            const int v = args.value(args.indexOf("--timeout") + 1).toInt(&okn);
            if (okn && v > 0) tmo = v;
        }
        const QJsonObject r = awaitTicketAnswer(id, tmo);
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        const QString st = r.value("status").toString();
        if (st == "ok") return 0;
        if (st == "unsure") return 2;       // 跟 --send 一致：unsure 不是答案
        if (st == "timeout") return 3;
        return 2;
    }
    if (args.contains("--forget")) {
        const QString id = args.value(args.indexOf("--forget") + 1);
        return emitRc(callDaemon({{"op", "forget"}, {"id", id}}, 5));
    }
    if (args.contains("--report")) {
        const int i = args.indexOf("--report");
        const QString id = args.value(i + 1);
        if (id.isEmpty()) { std::cerr << "用法：askd --report <票据id> [--status done|failed|skipped|partial] [--note 文本]" << std::endl; return 2; }
        QString st = "done", note;
        if (args.contains("--status")) st = args.value(args.indexOf("--status") + 1);
        if (args.contains("--note")) note = args.value(args.indexOf("--note") + 1);
        return emitRc(callDaemon({{"op", "report"}, {"id", id}, {"status", st}, {"note", note}}, 5));
    }
    if (args.contains("--revoke")) {
        const int i = args.indexOf("--revoke");
        const QString id = args.value(i + 1);
        if (id.isEmpty()) { std::cerr << "用法：askd --revoke <票据id> [--keep-policy]" << std::endl; return 2; }
        return emitRc(callDaemon({{"op", "revoke"}, {"id", id},
                                  {"keep_policy", args.contains("--keep-policy")}}, 5));
    }
    if (args.contains("--purge")) {
        int days = 30;
        if (args.contains("--older-than")) {
            QString v = args.value(args.indexOf("--older-than") + 1);
            v.remove('d');
            bool okNum = false;
            const int parsed = v.toInt(&okNum);
            if (okNum && parsed >= 0) days = parsed;
        }
        return emitRc(callDaemon({{"op", "purge"}, {"older_than_days", double(days)},
                                  {"force", args.contains("--force")}}, 20));
    }
    if (args.contains("--quiet")) {
        const int i = args.indexOf("--quiet");
        const QString a = args.value(i + 1), b = args.value(i + 2);
        if (a.isEmpty()) return emitRc(callDaemon({{"op", "quiet"}}, 5));
        if (a == "off") return emitRc(callDaemon({{"op", "quiet"}, {"clear", true}}, 5));
        return emitRc(callDaemon({{"op", "quiet"}, {"from", a}, {"to", b}}, 5));
    }
    if (args.contains("--doctor")) {
        const bool render = args.contains("--render");
        QJsonArray checks;
        auto chk = [&](const QString &name, bool ok, const QString &detail) {
            checks.append(QJsonObject{{"check", name}, {"ok", ok}, {"detail", detail}});
        };
        // 1) 二进制
        const QString self = QCoreApplication::applicationFilePath();
        chk("askd", QFileInfo(self).isExecutable(), self);
        chk("askwin", QFileInfo(askwinPath()).isExecutable(), askwinPath());
        chk("asktray", QFileInfo(QCoreApplication::applicationDirPath() + "/asktray").isExecutable(),
            QCoreApplication::applicationDirPath() + "/asktray");
        // 2) 显示环境
        const QByteArray disp = qgetenv("DISPLAY");
        void *xdpy = disp.isEmpty() ? nullptr : XOpenDisplay(nullptr);
        chk("display", xdpy != nullptr, disp.isEmpty() ? QString("DISPLAY 未设置") : QString::fromLocal8Bit(disp));
        if (xdpy) XCloseDisplay(xdpy);
        // 3) 守护
        const QJsonObject h = callDaemon({{"op", "health"}}, 5);
        const bool up = h.value("status").toString() == "ok";
        const QJsonObject hh = h.value("health").toObject();
        chk("daemon", up, up ? QString("pid %1，已跑 %2s，空闲 %3s")
                                   .arg(hh.value("pid").toInt()).arg(hh.value("uptime_s").toInt())
                                   .arg(hh.value("idle_s").toInt())
                             : QString("socket 不通：" + g_sock));
        chk("socket", !up ? false : QFile::exists(g_sock), g_sock);
        // 3.5) 渲染器：托管画卡的宿主管道。没人注册是常态，不判失败。
        {
            const QJsonObject rv = hh.value("renderer").toObject();
            chk("renderer", true,
                rv.isEmpty() ? QString("没有宿主注册，卡片仍由 askwin 画")
                             : QString("%1 pid %2，v%3，proto %4，caps %5 项")
                                   .arg(rv.value("client").toString())
                                   .arg(rv.value("pid").toInt())
                                   .arg(rv.value("version").toString())
                                   .arg(rv.value("proto").toInt())
                                   .arg(rv.value("caps").toArray().size()));
        }
        // 4) 目录可写
        for (const QString &d : {dataDir(), QFileInfo(policyPath()).absolutePath()}) {
            QFileInfo fi(d);
            chk("writable", fi.isWritable() && fi.isDir(), d);
        }
        // 5) 数据规模
        auto dirSize = [](const QString &d) {
            qint64 s = 0;
            QDir dd(d);
            for (const QFileInfo &fi : dd.entryInfoList({"*"}, QDir::Files)) s += fi.size();
            return s;
        };
        const int deferred = listTickets({"deferred"}).size();
        chk("tickets", true, QString("待答 %1，目录 %2 KB").arg(deferred)
                                 .arg(dirSize(ticketDir()) / 1024));
        const qint64 logKB = QFileInfo(logPath()).size() / 1024;
        chk("log", logKB < 5120, QString("%1 KB（>5MB 建议 --purge）").arg(logKB));
        // 6) 静默时段
        const QJsonObject st = readSettings();
        const QJsonObject q = st.value("quiet_hours").toObject();
        QString qw;
        const bool inq = inQuietHours(st, &qw);
        chk("quiet_hours", true, q.isEmpty() ? QString("未设置")
                                             : QString("%1–%2%3").arg(q.value("from").toString(),
                                                                      q.value("to").toString(),
                                                                      inq ? "（当前在静默）" : ""));
        // 7) 可选：真渲染一轮，抓白屏/崩溃
        if (render) {
            QTemporaryDir tmp;
            const QString ap = tmp.path() + "/ask.json", ansp = tmp.path() + "/ans.json";
            QJsonObject probe{{"headline", "doctor 渲染探针"}, {"mode", "choice"},
                              {"blocks", QJsonArray{QJsonObject{{"type", "choice_cards"},
                                  {"items", QJsonArray{QJsonObject{{"id", "ok"}, {"label", "好"}}}}}}}};
            QFile af(ap);
            af.open(QIODevice::WriteOnly);
            af.write(QJsonDocument(probe).toJson());
            af.close();
            QProcess p;
            p.setProcessChannelMode(QProcess::MergedChannels);
            p.start(askwinPath(), {ap, ansp, "--timeout", "8", "--selftest"});
            p.waitForFinished(12000);
            const bool ok = QFile::exists(ansp);
            chk("render", ok, ok ? QString("WebEngine 正常，答案已回传")
                                 : QString("渲染失败：%1").arg(QString::fromUtf8(p.readAll()).right(200)));
        }
        bool allOk = true;
        for (const auto &v : checks) if (!v.toObject().value("ok").toBool()) allOk = false;
        QJsonObject out{{"status", allOk ? "ok" : "warn"}, {"checks", checks}};
        std::cout << dumps(out).toUtf8().constData() << std::endl;
        return allOk ? 0 : 1;
    }

    if (args.contains("--deny")) {
        const int i = args.indexOf("--deny");
        const QString pat = args.value(i + 1);
        if (pat.isEmpty() || pat.startsWith("--")) {
            std::cerr << "用法：askd --deny '<key 或 通配>' [--reason 文本]" << std::endl; return 2;
        }
        QString reason;
        if (args.contains("--reason")) reason = args.value(args.indexOf("--reason") + 1);
        return emitRc(callDaemon({{"op", "deny.set"}, {"pattern", pat}, {"reason", reason}}, 5));
    }
    if (args.contains("--undeny")) {
        const QString pat = args.value(args.indexOf("--undeny") + 1);
        if (pat.isEmpty()) { std::cerr << "用法：askd --undeny '<pattern>'" << std::endl; return 2; }
        return emitRc(callDaemon({{"op", "deny.del"}, {"pattern", pat}}, 5));
    }

    if (args.contains("--policy")) {
        const int i = args.indexOf("--policy");
        const QString sub = args.value(i + 1);
        if (sub == "del") return emitRc(callDaemon({{"op", "policy.del"}, {"key", args.value(i + 2)}}, 5));
        if (sub == "set") {
            // 手写一条策略：--policy set <key> <choice>
            QJsonObject ans{{"event", "answer"}, {"choice", args.value(i + 3)}, {"scope", "always"}};
            return emitRc(callDaemon({{"op", "policy.set"}, {"key", args.value(i + 2)}, {"answer", ans}}, 5));
        }
        return emitRc(callDaemon({{"op", "policy.list"}}, 5));
    }

    if (args.contains("--log")) {
        const int n = args.value(args.indexOf("--log") + 1).toInt();
        QFile f(logPath());
        if (!f.open(QIODevice::ReadOnly)) { std::cout << "（暂无留档）" << std::endl; return 0; }
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
        const int from = qMax(0, lines.size() - (n > 0 ? n : 20));
        for (int i = from; i < lines.size(); ++i) std::cout << lines[i].toUtf8().constData() << '\n';
        return 0;
    }

    if (args.contains("--daemon")) {
        QLockFile lock(g_sock + ".lock");
        if (!lock.tryLock(0)) {
            std::cerr << "[askd] already running (lock held)" << std::endl;
            return 0;
        }
        Daemon d(g_sock);
        if (!d.start()) {
            std::cerr << "listen failed: " << g_sock.toStdString() << std::endl;
            return 2;
        }
        std::cerr << "[askd] listening " << g_sock.toStdString() << std::endl;
        return app.exec();
    }

    std::cerr << "用法：askd --daemon | --mcp | --ask <req.json> [--linger 秒] | --send <req.json|-> [--linger 秒] | --await <票据id> [--timeout 秒] | --health | --log [n]" << std::endl;
    return 2;
}
