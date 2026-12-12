// askwin —— ask-gateway 的窗口宿主（M3：QWebChannel 桥 + 树状向导）
//
// 读一份 ask 请求 JSON，弹一个 Qt WebEngine 窗口；页面通过 QWebChannel 把答案
// 回传给 C++（title 回传保留为降级路径），写盘后退出。
//
// 用法：
//   askwin ask.json answer.json [--timeout 90] [--selftest] [--shot out.png]
//   --selftest 下窗口不可见（offscreen），加载完成后自动点第一个选项，用于 CI。
#include <QApplication>
#include <QCloseEvent>
#include <QDebug>
#include <QEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonValue>
#include <QLabel>
#include <QMouseEvent>
#include <QScreen>
#include <QToolButton>
#include <QVBoxLayout>
#include "config.h"
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QVector>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QWebChannel>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <QDesktopServices>
#include <QWindow>
#include <QDir>
#include <QIcon>
#include <QByteArray>
#include "ask_icon.h"

QString g_answerPath;
QString g_engagedPath;
static bool g_integrated = false;
static QString g_theme = "doubao-light";
static bool g_selftest = false;
static QElapsedTimer g_clock;

static QString esc(const QString &s) {
    QString o = s;
    o.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;");
    return o;
}

// ---------- 树状向导 -> 一段内联 JSON，交给页面 JS 渲染 ----------
static QJsonObject wizardJson(const QJsonObject &blk) {
    return QJsonObject{
        {"root", blk.value("root")},
        {"nodes", blk.value("nodes")},
    };
}


static QString renderTable(const QJsonObject &blk) {
    QString h = "<div class='tblwrap'><table class='tbl'>";
    const QJsonArray cols = blk.value("columns").toArray();
    if (!cols.isEmpty()) {
        h += "<thead><tr>";
        for (const auto &c : cols) h += "<th>" + esc(c.toString()) + "</th>";
        h += "</tr></thead>";
    }
    h += "<tbody>";
    for (const auto &r : blk.value("rows").toArray()) {
        h += "<tr>";
        for (const auto &c : r.toArray()) h += "<td>" + esc(c.toString()) + "</td>";
        h += "</tr>";
    }
    h += "</tbody></table></div>";
    if (blk.value("caption").toString().size())
        h += "<p class='cap'>" + esc(blk.value("caption").toString()) + "</p>";
    return h;
}

static QString renderDiff(const QJsonObject &blk) {
    QString text = blk.value("text").toString();
    if (text.isEmpty()) return "";
    QString h = "<pre class='diff'>";
    for (const QString &ln : text.split('\n')) {
        QString cls = "ctx";
        if (ln.startsWith("+++") || ln.startsWith("---") || ln.startsWith("@@") || ln.startsWith("diff ")) cls = "hd";
        else if (ln.startsWith("+")) cls = "add";
        else if (ln.startsWith("-")) cls = "del";
        h += "<span class='" + cls + "'>" + esc(ln) + "\n</span>";
    }
    return h + "</pre>";
}

static QString renderMulti(const QJsonObject &blk) {
    // max>0 时卡上限；选中的先后顺序会编号显示——"选了三个"和"第一优先是谁"是两回事。
    const int cap = blk.value("max").toInt(0);
    QString h = "<div class='multi'" + (cap > 0 ? " data-max='" + QString::number(cap) + "'" : "") + ">";
    const bool hasTitle = blk.value("title").toString().size() > 0;
    if (hasTitle) h += "<div class='mt'>" + esc(blk.value("title").toString());
    if (hasTitle && cap > 0)
        h += QString::fromUtf8("<span class='mcap'>最多选 %1 个，按点击先后排序</span>").arg(cap);
    if (hasTitle) h += "</div>";
    for (const auto &i : blk.value("items").toArray()) {
        const QJsonObject o = i.toObject();
        h += "<label><input type='checkbox' data-pick='" + esc(o.value("id").toString()) + "'>"
             "<span class='ord'></span>"
             "<span><b>" + esc(o.value("label").toString()) + "</b>"
             + (o.value("note").toString().size()
                    ? "<div class='note'>" + esc(o.value("note").toString()) + "</div>" : "")
             + "</span></label>";
    }
    return h + "</div>";
}

static QString renderEvidence(const QJsonObject &blk) {
    const QJsonArray items = blk.value("items").toArray();
    if (items.isEmpty()) return "";
    QString h = "<details class='ev'><summary>依据 · " + QString::number(items.size()) + " 条（点开）</summary>";
    for (const auto &i : items) {
        const QJsonObject o = i.toObject();
        h += "<div class='e'><span class='lbl'>" + esc(o.value("label").toString()) + "</span>"
             + esc(o.value("text").toString()) + "</div>";
    }
    return h + "</details>";
}


// ---------- 主题 ----------
static QString escAttr(const QString &s) {
    QString o = esc(s);
    o.replace("\"", "&quot;").replace("'", "&#39;");
    return o;
}

// 图片：asklive:// 下读不了本地文件，所以把本地图读成 data:URI 内联
static QString imgTagCls(const QString &src, const QString &alt, const QString &cls) {
    if (src.isEmpty()) return QString();
    QString url = src;
    if (!src.startsWith("http://") && !src.startsWith("https://") && !src.startsWith("data:")) {
        QFile f(src);
        if (!f.open(QIODevice::ReadOnly))
            return "<div class='ph'>图片读不到：" + esc(src) + "</div>";
        if (f.size() > 12 * 1024 * 1024)
            return "<div class='ph'>图片超过 12MB，未内联：" + esc(src) + "</div>";
        const QByteArray raw = f.readAll();
        const QString low = src.toLower();
        QString mime = "image/png";
        if (low.endsWith(".jpg") || low.endsWith(".jpeg")) mime = "image/jpeg";
        else if (low.endsWith(".gif")) mime = "image/gif";
        else if (low.endsWith(".webp")) mime = "image/webp";
        else if (low.endsWith(".svg")) mime = "image/svg+xml";
        else if (low.endsWith(".bmp")) mime = "image/bmp";
        url = "data:" + mime + ";base64," + QString::fromLatin1(raw.toBase64());
    }
    return "<img class='" + cls + "' src='" + escAttr(url) + "' alt='" + escAttr(alt) + "'>";
}

static QString imgTag(const QString &src, const QString &alt) {
    return imgTagCls(src, alt, "shot");
}

static QString renderImage(const QJsonObject &blk) {
    const QString src = blk.value("path").toString(blk.value("src").toString());
    const QString cap = blk.value("caption").toString();
    QString h = "<div class='imgbox'>" + imgTag(src, cap);
    if (cap.size()) h += "<p class='cap'>" + esc(cap) + "</p>";
    return h + "</div>";
}

static QString renderCompare(const QJsonObject &blk) {
    const QJsonObject b = blk.value("before").toObject();
    const QJsonObject a = blk.value("after").toObject();
    QString h = "<div class='cmp'>";
    const QJsonObject sides[2] = {b, a};
    const char *kinds[2] = {"before", "after"};
    for (int i = 0; i < 2; ++i) {
        h += QString("<div class='cmpside %1'>").arg(kinds[i]);
        h += "<div class='cmplbl'>" + esc(sides[i].value("label").toString(i == 0 ? "改动前" : "改动后")) + "</div>";
        const QString s = sides[i].value("path").toString(sides[i].value("src").toString());
        if (!s.isEmpty()) h += imgTag(s, sides[i].value("label").toString());
        else if (sides[i].value("text").toString().size())
            h += "<pre class='code'>" + esc(sides[i].value("text").toString()) + "</pre>";
        h += "</div>";
    }
    h += "</div>";
    if (blk.value("caption").toString().size())
        h += "<p class='cap'>" + esc(blk.value("caption").toString()) + "</p>";
    return h;
}

static QString renderCode(const QJsonObject &blk) {
    const QString text = blk.value("text").toString();
    if (text.isEmpty()) return QString();
    const int start = blk.value("start").toInt(1);
    QVector<int> hl;
    for (const auto &v : blk.value("highlight").toArray()) hl.append(v.toInt());
    QString h = "<div class='codewrap'>";
    if (blk.value("title").toString().size())
        h += "<div class='codetitle'>" + esc(blk.value("title").toString()) + "</div>";
    h += "<pre class='code'>";
    const QStringList lines = text.split('\n');
    for (int i = 0; i < lines.size(); ++i) {
        const int n = start + i;
        h += QString("<span class='ln%1'><i>%2</i>%3\n</span>")
                 .arg(hl.contains(n) ? " hl" : "").arg(n).arg(esc(lines[i]));
    }
    return h + "</pre></div>";
}

static QString renderHtmlBlock(const QJsonObject &blk) {
    const QString text = blk.value("text").toString();
    if (text.isEmpty()) return QString();
    const int hgt = blk.value("height").toInt(240);
    QString h = "<div class='htmlbox'>";
    if (blk.value("title").toString().size())
        h += "<div class='codetitle'>" + esc(blk.value("title").toString()) + "</div>";
    // sandbox 不带 allow-scripts：HTML 只当画面，不执行脚本
    h += QString("<iframe class='htmiframe' sandbox height='%1' srcdoc=\"%2\"></iframe>")
             .arg(hgt).arg(escAttr(text));
    return h + "</div>";
}

static QString mdInline(QString s) {
    s = esc(s);
    s.replace(QRegularExpression("`([^`]+)`"), "<code>\\1</code>");
    s.replace(QRegularExpression("\\*\\*([^*]+)\\*\\*"), "<b>\\1</b>");
    s.replace(QRegularExpression("\\[([^\\]]+)\\]\\(([^)\\s]+)\\)"),
              "<a href=\"\\2\" target=\"_blank\">\\1</a>");
    return s;
}

static QString renderMd(const QJsonObject &blk) {
    const QString text = blk.value("text").toString();
    if (text.isEmpty()) return QString();
    QString h;
    bool inCode = false, inUl = false, inOl = false;
    QStringList para;
    auto flushPara = [&] {
        if (para.isEmpty()) return;
        h += "<p>" + mdInline(para.join(" ")) + "</p>";
        para.clear();
    };
    auto closeList = [&] {
        if (inUl) { h += "</ul>"; inUl = false; }
        if (inOl) { h += "</ol>"; inOl = false; }
    };
    const QRegularExpression ol("^\\d+[.)]\\s+(.*)$");
    for (const QString &ln : text.split('\n')) {
        if (ln.trimmed().startsWith("```")) {
            flushPara(); closeList();
            if (!inCode) { h += "<pre class='code md'>"; inCode = true; }
            else { h += "</pre>"; inCode = false; }
            continue;
        }
        if (inCode) { h += esc(ln) + "\n"; continue; }
        if (ln.trimmed().isEmpty()) { flushPara(); closeList(); continue; }
        int lvl = 0;
        while (lvl < 6 && lvl < ln.size() && ln.at(lvl) == '#') ++lvl;
        if (lvl > 0 && ln.size() > lvl && ln.at(lvl) == ' ') {
            flushPara(); closeList();
            h += QString("<h%1>%2</h%1>").arg(lvl).arg(mdInline(ln.mid(lvl + 1)));
            continue;
        }
        if (ln.startsWith("- ") || ln.startsWith("* ")) {
            flushPara();
            if (!inUl) { closeList(); h += "<ul>"; inUl = true; }
            h += "<li>" + mdInline(ln.mid(2)) + "</li>";
            continue;
        }
        const auto m = ol.match(ln);
        if (m.hasMatch()) {
            flushPara();
            if (!inOl) { closeList(); h += "<ol>"; inOl = true; }
            h += "<li>" + mdInline(m.captured(1)) + "</li>";
            continue;
        }
        if (ln.startsWith("> ")) { flushPara(); closeList(); h += "<blockquote>" + mdInline(ln.mid(2)) + "</blockquote>"; continue; }
        if (ln.trimmed() == "---" || ln.trimmed() == "***") { flushPara(); closeList(); h += "<hr>"; continue; }
        para << ln;
    }
    flushPara(); closeList();
    if (inCode) h += "</pre>";
    return "<div class='md'>" + h + "</div>";
}

// JSON 里 10 和 "10" 都可能出现：agent 写数字，人写字符串。QJsonValue::toString()
// 对数字返回空、toDouble() 对字符串返回 0，两边都不能直接用——这里的转换要都能吃。
static QString jvStr(const QJsonValue &v) {
    if (v.isString()) return v.toString();
    if (v.isDouble()) {
        const double d = v.toDouble();
        return qFuzzyCompare(d, double(qRound64(d))) ? QString::number(qRound64(d)) : QString::number(d);
    }
    if (v.isBool()) return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    return QString();
}

static QString jvNum(const QJsonValue &v) {
    if (v.isDouble()) return QString::number(v.toDouble());
    if (v.isString()) {
        bool ok = false;
        const double d = v.toString().trimmed().toDouble(&ok);
        if (ok) return QString::number(d);
    }
    return QString();
}

static QString renderForm(const QJsonObject &blk) {
    const QJsonArray fields = blk.value("fields").toArray();
    if (fields.isEmpty()) return QString();
    QString h = "<div class='form'>";
    if (blk.value("title").toString().size())
        h += "<div class='ft'>" + esc(blk.value("title").toString()) + "</div>";
    for (const auto &i : fields) {
        const QJsonObject f = i.toObject();
        const QString name = f.value("name").toString();
        if (name.isEmpty()) continue;
        QString type = f.value("type").toString();
        if (type.isEmpty()) type = "text";
        const QString label = f.value("label").toString(name);
        const bool req = f.value("required").toBool(false);
        const QString val = jvStr(f.value("value"));
        const QString ph = f.value("placeholder").toString();

        h += "<label class='fi'><span class='fl'>" + esc(label) + (req ? "<b>*</b>" : "") + "</span>";
        QString common = QString(" name='%1' data-name='%1' data-type='%2'")
                             .arg(escAttr(name), escAttr(type));
        if (req) common += " data-required='1'";
        if (f.value("pattern").toString().size())
            common += " data-pattern='" + escAttr(f.value("pattern").toString()) + "'";

        if (type == "textarea") {
            h += "<textarea" + common + " placeholder='" + escAttr(ph) + "'>" + esc(val) + "</textarea>";
        } else if (type == "select") {
            h += "<select" + common + ">";
            for (const auto &o : f.value("options").toArray()) {
                const QJsonObject oo = o.toObject();
                const QString ov = oo.contains("value") ? oo.value("value").toString()
                                                        : oo.value("id").toString();
                h += "<option value='" + escAttr(ov) + "'" + (ov == val ? " selected" : "") + ">"
                     + esc(oo.value("label").toString(ov)) + "</option>";
            }
            h += "</select>";
        } else if (type == "order") {
            h += "<ol class='order' data-name='" + escAttr(name) + "' data-type='order'>";
            for (const auto &o : f.value("options").toArray()) {
                const QJsonObject oo = o.toObject();
                const QString ov = oo.value("id").toString(oo.value("value").toString());
                h += "<li draggable='true' data-v='" + escAttr(ov) + "'>"
                     + esc(oo.value("label").toString(ov)) + "</li>";
            }
            h += "</ol>";
        } else if (type == "color") {
            // 取色器给眼睛用，hex 给人手填和复制用，色板给快速挑用。
            QString presets = "<span class='swset'>";
            QStringList cols;
            for (const auto &pv : f.value("presets").toArray()) cols << pv.toString();
            if (cols.isEmpty())
                cols = QStringList{"#4e6ef2", "#7b61ff", "#12a565", "#e08a00", "#d93b3b", "#1f2329"};
            for (const QString &c : cols)
                presets += "<i class='swp' data-c='" + escAttr(c) + "' style='background:" + escAttr(c)
                           + "' title='" + escAttr(c) + "'></i>";
            presets += "</span>";
            const QString cur = val.isEmpty() ? QStringLiteral("#4e6ef2") : val;
            h += "<span class='colrow'><input type='color' class='cpick' value='" + escAttr(cur)
                 + "'><input" + common + " class='hex' placeholder='#4e6ef2' value='"
                 + escAttr(val) + "'>" + presets + "</span>";
        } else if (type == "path" || type == "file") {
            h += "<span class='pathrow'><input" + common + " placeholder='" + escAttr(ph)
                 + "' value='" + escAttr(val) + "'>"
                 + "<button type='button' class='pick' data-mode='"
                 + (type == "path" ? "dir" : "file") + "'>浏览</button></span>";
        } else {
            QString extra;
            const QJsonObject lims = f.value("limits").toObject();
            auto lim = [&](const char *k) {
                if (f.contains(QString::fromLatin1(k))) return jvNum(f.value(QString::fromLatin1(k)));
                if (lims.contains(QString::fromLatin1(k))) return jvNum(lims.value(QString::fromLatin1(k)));
                return QString();
            };
            for (const char *k : {"min", "max", "step"}) {
                const QString v = lim(k);
                if (!v.isEmpty()) extra += QString(" %1='%2'").arg(k, v);
            }
            const QString t2 = (type == "secret") ? "password" : type;
            h += "<input type='" + escAttr(t2) + "'" + common + extra
                 + " placeholder='" + escAttr(ph) + "' value='" + escAttr(val) + "'>";
            if (type == "range") h += "<output class='rv'>" + esc(val) + "</output>";
        }
        if (f.value("help").toString().size())
            h += "<span class='fh'>" + esc(f.value("help").toString()) + "</span>";
        h += "</label>";
    }
    return h + "</div>";
}

static QString themeVars(const QString &t) {
    if (t == "aurora")
        return "--bg:#0a1020;--card:rgba(23,32,54,.72);--code:rgba(12,18,34,.86);--btn:rgba(30,42,70,.85);"
               "--on:rgba(44,66,116,.72);--line:rgba(122,162,255,.22);--line2:rgba(122,162,255,.38);"
               "--foot:rgba(10,16,32,.8);--accent-soft:rgba(44,66,116,.6);--accH:#8fb2ff;"
               "--fg:#e8eeff;--muted:#9aa8c8;--acc:#7aa2ff;--acc2:#5ee0b0;--accfg:#08101f";
    if (t == "cyber")
        return "--bg:#06060a;--card:#0e0f18;--code:#080910;--btn:#151726;--on:#1b1630;"
               "--line:#2a2440;--line2:#3d3560;--foot:rgba(6,6,10,.85);--accent-soft:#1b1630;--accH:#33ebff;"
               "--fg:#ece9ff;--muted:#8b86a8;--acc:#00e5ff;--acc2:#ff3ea5;--accfg:#041014";
    if (t == "paper")
        return "--bg:#f6f3ec;--card:#fffdf8;--code:#f2eee3;--btn:#ece7db;--on:#ece5d6;"
               "--line:#ddd6c8;--line2:#cbc2b1;--foot:rgba(255,253,248,.9);--accent-soft:#f0e7d8;--accH:#7a4d22;"
               "--fg:#221f1a;--muted:#6f6a5f;--acc:#8a5a2b;--acc2:#2f6b4f;--accfg:#ffffff";
    if (t == "graphite")
        return "--bg:#0e1014;--card:#171a21;--code:#0f1218;--btn:#1a1f27;--on:#1a2333;"
               "--line:#2b313c;--line2:#3a4250;--foot:rgba(14,16,20,.86);--accent-soft:#1a2333;--accH:#739dff;"
               "--fg:#e7eaf0;--muted:#98a0ad;--acc:#5b8cff;--acc2:#2bb673;--accfg:#0b1020";
    // 默认：豆包浅色
    return "--bg:#F6F7F9;--card:#FFFFFF;--code:#F4F5F8;--btn:#FFFFFF;--on:#F0F4FF;"
           "--line:#E6E8EE;--line2:#D8DCE4;--foot:rgba(255,255,255,.92);--accent-soft:#EDF2FF;--accH:#2F5BF0;"
           "--fg:#1A1D24;--muted:#6E7686;--acc:#3D6BFF;--acc2:#12B886;--accfg:#FFFFFF";
}

static QString themeExtra(const QString &t) {
    if (t == "aurora")
        return "body{background:radial-gradient(1100px 560px at 6% -18%,rgba(96,140,255,.52),transparent 58%),"
               "radial-gradient(900px 520px at 102% 8%,rgba(94,224,176,.26),transparent 56%),"
               "radial-gradient(800px 420px at 50% 122%,rgba(160,110,255,.22),transparent 60%),#070c1a}"
               ".card,details.ev,.multi{backdrop-filter:blur(12px)}"
               ".card{box-shadow:0 0 0 1px rgba(255,255,255,.04) inset,0 8px 30px rgba(4,10,30,.4)}"
               "button.primary{box-shadow:0 6px 22px rgba(122,162,255,.45)}";
    if (t == "cyber")
        return "body{background-image:radial-gradient(800px 300px at 50% -10%,rgba(255,62,165,.14),transparent 70%),"
               "linear-gradient(rgba(0,229,255,.075) 1px,transparent 1px),"
               "linear-gradient(90deg,rgba(0,229,255,.075) 1px,transparent 1px);"
               "background-size:100% 100%,26px 26px,26px 26px}"
               "h1{letter-spacing:.02em;text-shadow:0 0 18px rgba(0,229,255,.35)}"
               ".card{border-color:rgba(0,229,255,.18)}"
               ".card.on{box-shadow:0 0 0 1px rgba(0,229,255,.6),0 0 26px rgba(0,229,255,.18)}"
               "button.primary{box-shadow:0 0 20px rgba(0,229,255,.45)}";
    if (t == "doubao-light" || t.isEmpty())
        return "body{background:#F6F7F9}";
    if (t == "paper")
        return "body{background:linear-gradient(180deg,#faf7f0,#f3efe6)}"
               ".card,details.ev,.multi{box-shadow:0 2px 10px rgba(60,50,30,.06)}"
               "h1{font-family:\"Noto Serif CJK SC\",Georgia,serif}"
               "button.primary{background:var(--acc);color:#fff}";
    return "";
}

// 渲染：headline / detail / choice_cards / wizard / table / diff / multi / evidence
// 一个选项挂一块富预览：html / markdown / 图片 / 代码 / 表格 / diff / svg。
// Mermaid 走 svg 这条——Ask 不执行脚本，图表由 agent 侧转成 SVG 再送进来。
// 这样"给五个方案挑一个"才成立：左边点，右边看，不用来回滚屏对号。
static QString renderPreview(const QJsonObject &p) {
    const QString t = p.value("type").toString();
    if (t == "html") return renderHtmlBlock(p);
    if (t == "markdown" || t == "md") return renderMd(p);
    if (t == "image") return renderImage(p);
    if (t == "code") return renderCode(p);
    if (t == "table") return renderTable(p);
    if (t == "diff") return renderDiff(p);
    if (t == "svg") {
        const QString svg = p.value("text").toString();
        if (svg.isEmpty()) return QString();
        const int hgt = p.value("height").toInt(320);
        const QString wrap = "<body style=\"margin:0;display:flex;align-items:center;"
                             "justify-content:center;height:100%;background:#fff\">" + svg + "</body>";
        return QString("<iframe class='htmiframe' sandbox height='%1' srcdoc=\"%2\"></iframe>")
            .arg(hgt).arg(escAttr(wrap));
    }
    return QString();
}

static QString renderSplitCards(const QJsonObject &blk) {
    const QJsonArray items = blk.value("items").toArray();
    if (items.isEmpty()) return QString();
    QString list, panes;
    bool first = true;
    for (const auto &i : items) {
        const QJsonObject o = i.toObject();
        const QString id = escAttr(o.value("id").toString());
        const QString label = esc(o.value("label").toString());
        const QString cons = o.value("consequence").toString();
        const QString reason = o.value("reason").toString();
        list += "<div class='sitem" + QString(first ? " on" : "") + "' data-choice='" + id + "'>"
                "<div class='t'>" + label;
        if (o.value("recommended").toBool()) list += "<span class='badge'>推荐</span>";
        list += "</div>";
        if (!cons.isEmpty()) list += "<div class='why'>" + esc(cons) + "</div>";
        if (!reason.isEmpty()) list += "<div class='why'>" + esc(reason) + "</div>";
        list += "</div>";

        panes += "<div class='spanel' data-id='" + id + "'"
                 + QString(first ? "" : " style='display:none'") + ">";
        if (o.contains("preview")) panes += renderPreview(o.value("preview").toObject());
        else panes += "<div class='ph'>这个方案没有附带预览</div>";
        panes += "</div>";
        first = false;
    }
    return "<div class='split'><div class='slist'>" + list + "</div>"
           "<div class='sview'>" + panes + "</div></div>";
}

// ── 立场：模型对这件事的判断，单独一行，不埋在 detail 里 ────────────────
// stance 只决定颜色和标签用词，opinion 是正文；confidence 三点表把握。
static QString renderStance(const QJsonObject &ask) {
    const QString op = ask.value("opinion").toString().trimmed();
    if (op.isEmpty()) return QString();
    const QString st = ask.value("stance").toString().trimmed();
    const QString cf = ask.value("confidence").toString().trimmed();
    QString cls = "op", lb = "我的看法";
    if (st == "lean") lb = "我倾向于";
    else if (st == "against") { cls += " against"; lb = "我不建议"; }
    else if (st == "neutral") { cls += " neutral"; lb = "看不出明显优劣"; }
    else if (st == "recommend") lb = "我建议";
    int dots = 0;
    if (cf == "low") dots = 1;
    else if (cf == "mid" || cf == "medium") dots = 2;
    else if (cf == "high") dots = 3;
    QString meter;
    if (dots > 0) {
        QStringList ds;
        for (int i = 0; i < 3; ++i)
            ds << (i < dots ? "<i class='on'></i>" : "<i></i>");
        const QString cn = dots == 1 ? QString::fromUtf8("低") : dots == 2 ? QString::fromUtf8("中") : QString::fromUtf8("高");
        meter = "<span class='cf' title='" + escAttr(QString::fromUtf8("把握：") + cn) + "'>" + ds.join("") + "</span>";
    }
    return QString("<div class='%1'><span class='lb'>%2</span><span class='tx'>%3</span>%4</div>")
        .arg(cls, esc(lb), esc(op), meter);
}

// ── 评分卡：每行自带"谁更好 + 差多少"，省得读表的人自己做减法 ────────────
static bool scoreNum(const QJsonValue &v, double *out) {
    if (v.isDouble()) { *out = v.toDouble(); return true; }
    if (v.isString()) {
        const QString s = v.toString().trimmed();
        QString clean;
        for (const QChar c : s)
            if (c.isDigit() || c == '.' || c == '-' || c == '+') clean += c;
        bool ok = false;
        const double d = clean.toDouble(&ok);
        if (ok) { *out = d; return true; }
    }
    return false;
}

static QString fmtNum(double d) {
    QString s = QString::number(d, 'f', 2);
    while (s.endsWith('0')) s.chop(1);
    if (s.endsWith('.')) s.chop(1);
    return s;
}

static QString renderScorecard(const QJsonObject &blk) {
    QStringList cols;
    for (const auto &v : blk.value("columns").toArray()) cols << v.toString();
    const QJsonArray rows = blk.value("rows").toArray();
    if (cols.size() < 2 || rows.isEmpty()) return QString();
    // 支配关系：某列在所有可比指标上都不优于另一列 → 删掉它不影响任何取舍。
    // 这是唯一能由数据单方面说出口的"推荐"：不需要权重，也不替人设偏好。
    const int nCol = cols.size();
    QVector<QVector<double>> M(nCol);
    QVector<QVector<char>> OK(nCol);
    QVector<bool> DIRs;
    int comparable = 0;
    for (const auto &rv2 : rows) {
        const QJsonObject r2 = rv2.toObject();
        const QString bt = r2.value("better").toString();
        const bool dir = (bt == "lower" || bt == "higher");
        DIRs.append(dir);
        const QJsonArray v2 = r2.value("values").toArray();
        bool rowOk = dir && v2.size() == nCol;
        for (int i = 0; i < nCol; ++i) {
            double d = 0;
            const bool ok = scoreNum(v2.at(i), &d);
            M[i].append(d); OK[i].append(ok ? 1 : 0);
            if (!ok) rowOk = false;
        }
        if (rowOk) comparable++;
    }
    // i 是否全面优于 j（返回严格优于的项数；任一项更差即判否）
    auto tally = [&](int i, int j, int *worseOfJ) {
        int w = 0; bool strict = false;
        for (int r = 0; r < rows.size(); ++r) {
            if (!DIRs[r] || !OK[i][r] || !OK[j][r]) continue;
            const bool hi = rows.at(r).toObject().value("better").toString() == "higher";
            const double a = hi ? M[i][r] : -M[i][r];
            const double b = hi ? M[j][r] : -M[j][r];
            if (a > b + 1e-12) { w++; strict = true; }
            else if (a < b - 1e-12) return false;
        }
        if (worseOfJ) *worseOfJ = w;
        return strict;
    };
    QVector<int> domBy(nCol, -1), domWorse(nCol, 0);
    for (int j = 0; j < nCol; ++j)
        for (int i = 0; i < nCol && domBy[j] < 0; ++i) {
            if (i == j) continue;
            int w = 0;
            if (tally(i, j, &w)) { domBy[j] = i; domWorse[j] = w; }
        }

    const QString lastHead = cols.size() == 2
        ? QString::fromUtf8("%1 对 %2").arg(cols.last(), cols.first())
        : QString::fromUtf8("末列对首列");
    QString h = "<div class='sc'><table><thead><tr><th class='nm'>指标</th>";
    for (int i = 0; i < cols.size(); ++i) {
        h += "<th>" + esc(cols[i]);
        if (domBy[i] >= 0)
            h += "<span class='scdom' title='在所有可比指标上都不优于 ";
        if (domBy[i] >= 0) h += escAttr(cols[domBy[i]]) + "'>各项不优</span>";
        h += "</th>";
    }
    h += "<th class='dl'>" + esc(lastHead) + "</th></tr></thead><tbody>";
    for (const auto &rv : rows) {
        const QJsonObject r = rv.toObject();
        QString name = r.value("name").toString();
        if (name.isEmpty()) name = QString::fromUtf8("指标");
        const QString unit = r.value("unit").toString();
        // better 不再默认 lower：写"得分/可移植性"这类维度时，默认值会把好方案标红。
        // 不声明就不上色、不标最好，只把差值当数字摆出来。
        const QString better = r.value("better").toString();
        const bool dirOk = (better == "lower" || better == "higher");
        const QJsonArray vals = r.value("values").toArray();
        QVector<double> nums(vals.size(), 0.0);
        QVector<bool> isNum(vals.size(), false);
        double maxAbs = 0;
        for (int i = 0; i < vals.size(); ++i) {
            double d = 0;
            if (scoreNum(vals[i], &d)) { nums[i] = d; isNum[i] = true; maxAbs = qMax(maxAbs, qAbs(d)); }
        }
        // 最好的一列：按 better 方向取极值
        int best = -1;
        for (int i = 0; i < vals.size() && dirOk; ++i) {
            if (!isNum[i]) continue;
            if (best < 0) { best = i; continue; }
            if (better == "higher" ? nums[i] > nums[best] : nums[i] < nums[best]) best = i;
        }
        // 并列最好就不加粗任何一列：只加粗甲、乙看着一样，等于凭空说甲赢了
        if (best >= 0) {
            int tie = 0;
            for (int i = 0; i < vals.size(); ++i)
                if (isNum[i] && qAbs(nums[i] - nums[best]) < 1e-9) tie++;
            if (tie > 1) best = -1;
        }
        h += "<tr><td class='nm'>" + esc(name);
        if (!unit.isEmpty()) h += "<span class='u'>" + esc(unit) + "</span>";
        h += "</td>";
        for (int i = 0; i < vals.size(); ++i) {
            h += "<td class='num";
            if (i == best && vals.size() > 1) h += " best";
            h += "'>";
            h += isNum[i] ? esc(fmtNum(nums[i])) : esc(vals[i].toVariant().toString());
            if (isNum[i] && maxAbs > 0) {
                const int w = int(qRound(qAbs(nums[i]) / maxAbs * 100.0));
                h += "<span class='mb'><i style='width:" + QString::number(w) + "%'></i></span>";
            }
            h += "</td>";
        }
        // 差值：末列对首列，方向对得上才好算好坏
        QString chip;
        if (isNum.first() && isNum.last() && nums.size() >= 2 && qAbs(nums.first()) > 1e-9) {
            const double pct = (nums.last() - nums.first()) / qAbs(nums.first()) * 100.0;
            QString cls2 = "flat", txt;
            if (qAbs(pct) < 0.5) txt = QString::fromUtf8("≈ 持平");
            else {
                txt = (pct > 0 ? "+" : "−") + (qAbs(pct) < 10 ? QString::number(qAbs(pct), 'f', 1)
                                                              : QString::number(qRound(qAbs(pct)))) + "%";
                if (dirOk) {
                    const bool good = better == "higher" ? pct > 0 : pct < 0;
                    cls2 = good ? "good" : "bad";
                }
            }
            chip = "<span class='chip " + cls2 + "'>" + esc(txt) + "</span>";
        } else {
            chip = "<span class='chip flat'>—</span>";
        }
        h += "<td class='dl'>" + chip + "</td></tr>";
    }
    h += "</tbody></table>";
    QString src = blk.value("source").toString().trimmed();
    h += "<p class='src'>";
    if (src.isEmpty()) h += QString::fromUtf8("数据出处：<span class='nosrc'>无出处</span>");
    else h += QString::fromUtf8("数据出处：") + esc(src);
    h += "</p>";
    QString note;
    if (comparable > 0) {
        QStringList parts;
        for (int j = 0; j < nCol; ++j)
            if (domBy[j] >= 0)
                parts << QString::fromUtf8("「%1」比「%2」差 %3 项、一项没赢")
                             .arg(cols[j], cols[domBy[j]]).arg(domWorse[j]);
        if (!parts.isEmpty())
            note = parts.join(QString::fromUtf8("；"))
                 + QString::fromUtf8("。只按这张表，这几列可以排除。");
        else if (nCol >= 3)
            note = QString::fromUtf8("没有一列全项占优：各有短板，取舍取决于你更在意哪一项。");
        else if (nCol == 2) {
            // 两列完全打平时不能说"各有所长"——那是在暗示它们有区别
            bool allEq = true;
            for (int r = 0; r < rows.size(); ++r)
                if (DIRs[r] && OK[0][r] && OK[1][r] && qAbs(M[0][r] - M[1][r]) > 1e-9) { allEq = false; break; }
            note = allEq
                ? QString::fromUtf8("两列在这张表上完全打平，只看数据没有区别——差异得从表外找。")
                : QString::fromUtf8("两列各有所长，没有一方在所有指标上都占优。");
        }
    }
    if (!note.isEmpty()) h += "<p class='scnote'>" + note + "</p>";
    h += "</div>";
    return h;
}

// ── 试听：音频不内联就播不了（asklive:// 读不到本地文件），所以读成 data:URI ──
static QString audioTag(const QString &src, const QString &cls, QString *err) {
    if (src.isEmpty()) { if (err) *err = QString::fromUtf8("这条没给音频路径"); return QString(); }
    QString url = src;
    if (!src.startsWith("http://") && !src.startsWith("https://") && !src.startsWith("data:")) {
        QFile f(src);
        if (!f.open(QIODevice::ReadOnly)) {
            if (err) *err = QString::fromUtf8("音频读不到：") + src;
            return QString();
        }
        if (f.size() > 9 * 1024 * 1024) {
            if (err) *err = QString::fromUtf8("音频超过 9MB，未内联：") + src;
            return QString();
        }
        const QByteArray raw = f.readAll();
        const QString low = src.toLower();
        QString mime = "audio/wav";
        if (low.endsWith(".mp3")) mime = "audio/mpeg";
        else if (low.endsWith(".ogg") || low.endsWith(".opus")) mime = "audio/ogg";
        else if (low.endsWith(".flac")) mime = "audio/flac";
        else if (low.endsWith(".m4a") || low.endsWith(".aac")) mime = "audio/mp4";
        url = "data:" + mime + ";base64," + QString::fromLatin1(raw.toBase64());
    }
    return "<audio class='" + cls + "' preload='metadata' src='" + escAttr(url) + "'></audio>";
}

static QString renderAudition(const QJsonObject &blk) {
    const QJsonArray tracks = blk.value("tracks").toArray();
    if (tracks.isEmpty()) return QString();
    const QString script = blk.value("script").toString().trimmed();
    QString h = "<div class='adbox'>";
    if (!script.isEmpty())
        h += "<div class='adscr'><span class='lb'>同一句话</span><span class='tx'>" + esc(script) + "</span></div>";
    h += "<div class='adtracks'>";
    for (const auto &tv : tracks) {
        const QJsonObject t = tv.toObject();
        const QString id = t.value("id").toString();
        if (id.isEmpty()) continue;
        QString label = t.value("label").toString();
        if (label.isEmpty()) label = id;
        const QString note = t.value("note").toString();
        QString err;
        const QString at = audioTag(t.value("path").toString(t.value("src").toString()), "srcaud", &err);
        h += "<div class='ad" + QString(err.isEmpty() ? "" : " bad") + "' data-choice='" + escAttr(id)
             + "' data-id='" + escAttr(id) + "'>";
        h += "<button class='pb' type='button' data-aud='" + escAttr(id) + "' title='播放'><i></i></button>";
        h += "<div class='meta'><div class='t'>" + esc(label);
        if (!note.isEmpty()) h += "<span class='note'>" + esc(note) + "</span>";
        h += "</div><span class='pr'><i></i></span>";
        h += "<div class='err'>" + esc(err.isEmpty()
                 ? QString::fromUtf8("这个格式本机解不了（缺解码器），换 WAV 再试") : err) + "</div></div>";
        h += "<span class='ms'>" + QString(err.isEmpty() ? "--:--" : "—") + "</span>";
        h += at;
        h += "</div>";
    }
    h += "</div>";
    if (blk.value("caption").toString().size())
        h += "<p class='cap'>" + esc(blk.value("caption").toString()) + "</p>";
    return h + "</div>";
}

// ── 前提块：这个方案靠什么成立，不成立会怎样 ──────────────────────────
// 决策翻车极少因为算错，多因为"大家都默认的那个前提"没人写出来。
static QString renderAssumptions(const QJsonObject &blk) {
    const QJsonArray items = blk.value("items").toArray();
    if (items.isEmpty()) return QString();
    QString body;
    int idx = 0;
    for (const auto &v : items) {
        const QJsonObject it = v.toObject();
        const QString t = it.value("text").toString().trimmed();
        if (t.isEmpty()) continue;
        ++idx;
        const QString r = it.value("risk").toString().trimmed();
        const QString n = QString::number(idx);
        // 前提可以逐条否掉：人第一次能说"你这个前提就不成立"，而不是只能在给定选项里挑。
        body += "<div class='asmi' data-i='" + n + "'>"
                "<button class='asmo' type='button'>否掉</button>"
                "<div class='asmt'>" + esc(t) + "</div>";
        if (!r.isEmpty())
            body += "<div class='asmr'><span class='k'>不成立会怎样</span>" + esc(r) + "</div>";
        body += "<input type='checkbox' class='asmcb' data-name='rej_" + n
              + "' data-type='check' style='display:none'></div>";
    }
    if (body.isEmpty()) return QString();
    QString title = blk.value("title").toString();
    if (title.isEmpty()) title = QString::fromUtf8("这套方案成立的前提");
    return "<div class='asm'><div class='asmhd'>" + esc(title)
         + "</div><div class='asmwarn' hidden></div>" + body + "</div>";
}

// ── 权重块：多指标互相打架时，权交给用户，Ask 只负责算 ──────────────────
// 归一化按每行的 min/max、方向按 better；权重只决定相加时的相对份量。
// 数据不重复录入——直接引用同一个请求里的第 ref 个 scorecard。
static QString renderWeights(const QJsonObject &blk,
                             const QVector<QJsonArray> &rowsOf,
                             const QVector<QJsonArray> &colsOf) {
    const int ref = blk.value("ref").toInt(0);
    if (ref < 0 || ref >= rowsOf.size()) return QString();
    const QJsonArray cols = colsOf[ref];
    const QJsonArray src = rowsOf[ref];
    if (cols.size() < 2 || src.isEmpty()) return QString();

    QJsonArray rows;
    QStringList labels, noDir;
    for (const auto &rv : src) {
        const QJsonObject r = rv.toObject();
        const QJsonArray vals = r.value("values").toArray();
        if (vals.size() != cols.size()) continue;
        QJsonArray vs;
        bool allNum = true;
        for (const auto &v : vals) {
            double d = 0;
            if (!scoreNum(v, &d)) { allNum = false; break; }
            vs.append(d);
        }
        if (!allNum) continue;   // 文字维度没法算归一化，不参与加权
        // 没有 better 就没法判断"变大算好还是算坏"。以前缺省按 lower 算，
        // 于是"得分"这类越大越好的指标会被算反——整张总分是反的，还不报错。
        // 现在：不参与加权，并在下面点名，让 agent 去补方向。
        const QString bt = r.value("better").toString();
        if (bt != "lower" && bt != "higher") {
            noDir << r.value("name").toString();
            continue;
        }
        rows.append(QJsonObject{{"n", r.value("name").toString()},
                                {"b", bt},
                                {"v", vs}});
        labels << r.value("name").toString();
    }
    if (rows.size() < 2) {
        QString msg;
        if (!noDir.isEmpty())
            msg = QString::fromUtf8("这几行没写 better（越大越好还是越小越好），加不了权重：")
                + esc(noDir.join(QString::fromUtf8("、")))
                + QString::fromUtf8("。让 agent 补上方向再来调。");
        else
            msg = QString::fromUtf8("可加权的数字行不足两行，算不出总分。");
        return "<div class='wnodir'>" + msg + "</div>";
    }

    const int w0 = qMax(5, (100 / rows.size() / 5) * 5);
    QJsonObject payload{{"c", cols}, {"r", rows}};
    QString title = blk.value("title").toString();
    if (title.isEmpty())
        title = QString::fromUtf8("给这几项分配权重 —— 拖一下，下面的总分跟着变");

    QString h = "<div class='wgt' data-w='" +
                escAttr(QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact))) + "'>";
    h += "<div class='wghd'>" + esc(title) + "</div>";
    for (int i = 0; i < rows.size(); ++i) {
        h += "<div class='wsl'><span class='wl'>" + esc(labels[i]) + "</span>"
             "<input type='range' min='0' max='100' step='5' value='" + QString::number(w0) + "'"
             " data-name='w_" + escAttr(labels[i]) + "' data-type='range'>"
             "<span class='wv'>" + QString::number(w0) + "</span></div>";
    }
    h += "<div class='wres'></div>";
    if (!noDir.isEmpty())
        h += "<div class='wnodir'>" + esc(noDir.join(QString::fromUtf8("、")))
           + QString::fromUtf8(" 没写 better，没算进总分——方向不明的话，算出来的分数会是反的。") + "</div>";
    h += "</div>";
    return h;
}

// ── 时间线：谁在第几步、哪一步会卡住 ──────────────────────────────────
// 一列时间 + 状态点 + 说明。状态只管三种：done 已完成 / now 正在这里 / todo 之后。
static QString renderTimeline(const QJsonObject &blk) {
    const QJsonArray items = blk.value("items").toArray();
    if (items.isEmpty()) return QString();
    QString body;
    for (const auto &v : items) {
        const QJsonObject it = v.toObject();
        const QString t = it.value("title").toString().trimmed();
        if (t.isEmpty()) continue;
        QString st = it.value("state").toString();
        if (st != "done" && st != "now") st = "todo";
        const QString at = it.value("at").toString();
        const QString note = it.value("note").toString();
        const QString dur = it.value("dur").toString();
        body += "<div class='tli " + st + "'>"
                "<div class='tlat'>" + esc(at) + "</div>"
                "<div class='tldot'></div>"
                "<div class='tlbody'><div class='tlt'>" + esc(t);
        if (!dur.isEmpty()) body += "<span class='tldur'>" + esc(dur) + "</span>";
        body += "</div>";
        if (!note.isEmpty()) body += "<div class='tln'>" + esc(note) + "</div>";
        body += "</div></div>";
    }
    if (body.isEmpty()) return QString();
    QString title = blk.value("title").toString();
    QString h = "<div class='tl'>";
    if (!title.isEmpty()) h += "<div class='tlhd'>" + esc(title) + "</div>";
    return h + body + "</div>";
}

// 块渲染不出来就留个印子。以前选择是"什么都不画"，于是字段写错和"本来就没内容"
// 长得一模一样，人只会以为问题是空的。宁可难看一点，也要让人知道这里少了一块。
static QString badBlock(const QString &type) {
    const QString t = type.isEmpty() ? QString::fromUtf8("（缺 type）") : type;
    return "<div class='blkbad'>" + QString::fromUtf8("块 <code>") + esc(t) + "</code> "
         + QString::fromUtf8("没有渲染出内容：字段对不上，或者数据是空的。"
                             "常见坑——diff 要 <code>text</code>（统一 diff 文本），"
                             "compare 要 <code>before</code>/<code>after</code>，"
                             "scorecard 要 <code>rows[].values</code>，"
                             "audition 要 <code>tracks[].path</code>，"
                             "choice_cards 要 <code>items[]</code>。") + "</div>";
}

static QString buildHtml(const QJsonObject &ask) {
    const QString theme = ask.value("theme").toString().isEmpty() ? g_theme : ask.value("theme").toString();
    const QString headline = ask.value("headline").toString();
    const QString detail = ask.value("detail").toString();
    QString content;
    QJsonArray wizards;
    const QJsonArray items = ask.value("blocks").toArray();
    // weights 引用"第几个 scorecard"，先把它们的行与列存下来，避免重复录入数据
    QVector<QJsonArray> scRows, scCols;
    for (const auto &b : items) {
        const QJsonObject blk = b.toObject();
        if (blk.value("type").toString() == "scorecard") {
            scRows.append(blk.value("rows").toArray());
            scCols.append(blk.value("columns").toArray());
        }
    }
    for (const auto &b : items) {
        const QJsonObject blk = b.toObject();
        const QString type = blk.value("type").toString();
        const int sizeBefore = content.size();
        if (type == "choice_cards" && blk.value("items").toArray().isEmpty()) {
            content += badBlock(type);
            continue;
        }
        if (type == "choice_cards") {
            // 颜色 / 缩略图是给"选样式"用的：光有文字，用户没法判断红色和绿色哪个好看。
            // 带 color 或 thumb 的卡片改走 vis 布局——圆点挪右上角，内容从顶部排。
            const QString layout = blk.value("layout").toString();
            if (layout == "split") {
                content += renderSplitCards(blk);
            } else {
            const bool row = layout == "row";
            content += row ? "<div class='cards row'>" : "<div class='cards'>";
            for (const auto &it : blk.value("items").toArray()) {
                const QJsonObject o = it.toObject();
                const QString cons = o.value("consequence").toString();
                const QString reason = o.value("reason").toString();
                const QString color = o.value("color").toString();
                const QString thumb = o.value("thumb").toString(o.value("image").toString());
                const QString cid = escAttr(o.value("id").toString());
                const bool vis = !color.isEmpty() || !thumb.isEmpty();
                // needs：这张卡依赖第几条前提（从 1 数）。前提被否掉时卡片标出来，但不拦着点。
                QString needsAttr;
                const QJsonArray needs = o.value("needs").toArray();
                if (!needs.isEmpty()) {
                    QStringList ns;
                    for (const auto &n : needs) ns << QString::number(n.toInt());
                    needsAttr = " data-needs='" + ns.join(",") + "'";
                }
                QString card = "<div class='card" + QString(vis ? " vis" : "")
                               + "' data-choice='" + cid + "'" + needsAttr
                               + " onclick=\"pick(this,'" + cid + "')\">";
                if (!thumb.isEmpty())
                    card += imgTagCls(thumb, o.value("label").toString(), "th");
                else if (!color.isEmpty())
                    card += "<div class='sw' style='background:" + escAttr(color) + "'></div>";
                card += "<div class='t'><span class='cl'>" + esc(o.value("label").toString()) + "</span>";
                if (o.value("recommended").toBool()) card += "<span class='badge'>推荐</span>";
                if (!needs.isEmpty()) card += "<span class='cvoid' hidden>前提被你否掉</span>";
                card += "</div>";
                if (!cons.isEmpty()) card += "<div class='why'>" + esc(cons) + "</div>";
                if (!reason.isEmpty()) card += "<div class='rs'>" + esc(reason) + "</div>";
                card += "</div>";
                content += card;
            }
            content += "</div>";
            }
        } else if (type == "wizard") {
            content += "<div id='wizardBox'></div>";
            wizards.append(wizardJson(blk));
        } else if (type == "table") {
            content += renderTable(blk);
        } else if (type == "diff") {
            content += renderDiff(blk);
        } else if (type == "multi_list") {
            content += renderMulti(blk);
        } else if (type == "evidence") {
            content += renderEvidence(blk);
        } else if (type == "image") {
            content += renderImage(blk);
        } else if (type == "compare") {
            content += renderCompare(blk);
        } else if (type == "code") {
            content += renderCode(blk);
        } else if (type == "html") {
            content += renderHtmlBlock(blk);
        } else if (type == "markdown") {
            content += renderMd(blk);
        } else if (type == "form") {
            content += renderForm(blk);
        } else if (type == "scorecard") {
            content += renderScorecard(blk);
        } else if (type == "audition") {
            content += renderAudition(blk);
        } else if (type == "assumptions") {
            content += renderAssumptions(blk);
        } else if (type == "weights") {
            content += renderWeights(blk, scRows, scCols);
        } else if (type == "timeline") {
            content += renderTimeline(blk);
        }
        if (content.size() == sizeBefore) content += badBlock(type);
    }
    // 决策三问：为什么现在要人来定、答应之后会改变什么、还能不能反悔。
    // 这三行比一段 detail 更省认知——用户先看结论，再看细节。
    QString briefHtml;
    {
        const QString why = ask.value("why").toString().trimmed();
        const QString impact = ask.value("impact").toString().trimmed();
        const QString rv = ask.value("reversible").toString().trimmed();
        QString pill, rtxt;
        if (rv == "yes") pill = "<span class='revb y'>可撤回</span>";
        else if (rv == "partial") pill = "<span class='revb p'>部分可撤</span>";
        else if (rv == "no") pill = "<span class='revb n'>不可撤回</span>";
        else if (!rv.isEmpty()) rtxt = esc(rv);
        QStringList rows;
        if (!why.isEmpty())
            rows << QString("<div class='br'><span class='k'>为什么现在问</span><span class='v'>%1</span></div>").arg(esc(why));
        if (!impact.isEmpty())
            rows << QString("<div class='br'><span class='k'>会改变什么</span><span class='v'>%1</span></div>").arg(esc(impact));
        if (!pill.isEmpty() || !rtxt.isEmpty())
            rows << QString("<div class='br'><span class='k'>能否撤回</span><span class='v'>%1%2</span></div>").arg(pill, rtxt);
        if (!rows.isEmpty()) briefHtml = "<div class='brief'>" + rows.join("") + "</div>";
    }

    // 冲突提示：同 key 的旧问题还挂在待答箱里
    QString conflictHtml;
    const QJsonArray cf = ask.value("conflict").toArray();
    if (!cf.isEmpty()) {
        conflictHtml = "<div class='warn'>待答箱里还有没答的相关决定：";
        QStringList ks;
        for (const auto &v : cf) ks << "<b>" + esc(v.toString()) + "</b>";
        conflictHtml += ks.join("、") + "。这次的答案会覆盖它们。</div>";
    }
    // 立场：用户要的是"agent 有意见就说出来"，所以摆在 detail 下面、brief 上面
    const QString stanceHtml = renderStance(ask);
    const QString wizardData =
        QJsonDocument(wizards).toJson(QJsonDocument::Compact);

    // 超时兜底：agent 写了 default，就把它摆出来，人至少知道"没人答会变成什么"。
    // 剩余时间交给顶部那条进度条表达；这里只交代后果，不报秒数——报秒数既重复又像催命。
    const QString dflt = ask.value("default").toString().trimmed();
    QString deadlineHtml;
    if (dflt.isEmpty())
        deadlineHtml = QString::fromUtf8("没人回答的话：<b>按不执行处理</b>，问题转入待答箱");
    else
        deadlineHtml = QString::fromUtf8("没人回答的话：<b>按「")
                     + esc(dflt)
                     + QString::fromUtf8("」继续</b>（agent 预设的兜底，不算你答的）");

    // mode=text：这次要的是一段话，不是挑选项。remark 从"可空的备注"升为主输入位。
    const bool textMode = ask.value("mode").toString() == "text";
    const QString remarkHtml = textMode
        ? QString::fromUtf8("<div class='rmlabel'>你的回答</div>"
                            "<textarea id=\"remark\" placeholder=\"直接把回答写在这里。写清要什么、"
                            "不要什么，agent 会照这个做\"></textarea>")
        : QString::fromUtf8("<textarea id=\"remark\" placeholder=\"补充意见（可空）\"></textarea>");

    return QString(R"HTML(
<!DOCTYPE html><html lang="zh-CN"><head><meta charset="utf-8"><style>
:root{__THEMEVARS__}
*{box-sizing:border-box}
html{-webkit-font-smoothing:antialiased}
body{margin:0;padding:0;background:var(--bg);color:var(--fg);
 font:14px/1.62 "Noto Sans CJK SC","PingFang SC",system-ui,sans-serif}
/* 正文栏线只由 #page 决定：以前是 body>* 自动居中，块自己写一句 margin:0 20px 就把居中顶掉，
   于是卡片落在 28、分栏落在 60，同屏两条左栏线。收进一层容器后，块怎么写 margin 都跑不偏。 */
#page{max-width:1080px;margin:0 auto;padding:26px 26px 88px}

h1{font-size:17px;font-weight:600;letter-spacing:.01em;margin:0 0 6px;line-height:1.45;
 display:flex;align-items:center;gap:8px;flex-wrap:wrap}
p.sub{color:var(--muted);font-size:12.5px;line-height:1.7;margin:0 0 18px;white-space:pre-wrap}
p.sub.clip{max-height:5.15em;overflow:hidden;
 -webkit-mask-image:linear-gradient(180deg,#000 60%,transparent)}
.more{background:none;border:0;height:auto;padding:0;margin:-8px 0 16px;color:var(--acc);font-size:12px;cursor:pointer}
.more:hover{color:var(--accH);text-decoration:underline}

@media (min-width:900px){
 #page{padding:22px 28px 84px}
 .cards{grid-template-columns:repeat(auto-fit,minmax(250px,1fr))}
}
.lv3{font-size:11px;font-weight:600;color:#9A5B00;background:#FFF4E0;border:1px solid #F7DEB4;
 border-radius:6px;padding:1px 7px;letter-spacing:0}
.badge{font-size:11px;font-weight:600;background:var(--accent-soft);color:var(--acc);
 border-radius:6px;padding:1px 7px;margin-left:8px;vertical-align:1px;letter-spacing:0}

.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(230px,1fr));gap:12px;margin-top:4px}
.card{position:relative;border:1px solid var(--line);border-radius:12px;padding:14px 16px 14px 42px;
 background:var(--card);cursor:pointer;box-shadow:0 1px 2px rgba(16,24,40,.04);
 transition:border-color .14s ease,box-shadow .14s ease,background .14s ease,transform .14s ease}
.card:hover{border-color:var(--line2);box-shadow:0 4px 14px rgba(16,24,40,.07);transform:translateY(-1px)}
.card:before{content:"";position:absolute;left:15px;top:15px;width:15px;height:15px;border-radius:50%;
 border:1.5px solid var(--line2);background:#fff;transition:all .14s ease}
.card.on{border-color:var(--acc);background:var(--accent-soft);box-shadow:0 0 0 3px rgba(61,107,255,.13)}
.card.on:before{border-color:var(--acc);border-width:4.5px}
.t{font-weight:600;font-size:13.5px;line-height:1.5}
.why{font-size:12px;color:var(--muted);margin-top:5px;line-height:1.6}

.brief{margin:2px 0 16px;background:#FAFBFC;border:1px solid var(--line);border-radius:10px;padding:6px 0}
.brief .br{display:flex;gap:12px;padding:4px 14px;font-size:12.5px;line-height:1.55}
.brief .k{flex:0 0 76px;color:var(--muted);font-size:11.5px;letter-spacing:.02em;padding-top:2px}
.brief .v{color:#3A4152;min-width:0;word-break:break-word}
.revb{display:inline-block;font-size:11px;font-weight:600;border-radius:5px;padding:0 6px;
 border:1px solid;vertical-align:1px;letter-spacing:0}
.revb.y{color:#0E7C4A;background:#EAF8F1;border-color:#CDEEDD}
.revb.p{color:#8A5A00;background:#FFF8EA;border-color:#F2D9A8}
.revb.n{color:#A23B36;background:#FDF0EF;border-color:#F6D5D2}

.tblwrap{max-height:340px;overflow:auto;margin-top:14px;border:1px solid var(--line);border-radius:10px;
 background:var(--card)}
table.tbl{width:100%;border-collapse:separate;border-spacing:0;font-size:12.5px}
table.tbl th,table.tbl td{border-bottom:1px solid var(--line);padding:8px 12px;text-align:left}
table.tbl th{background:#FAFBFC;color:var(--muted);font-weight:600;position:sticky;top:0;z-index:1;
 box-shadow:inset 0 -1px 0 var(--line)}
table.tbl tr:last-child td{border-bottom:0}
p.cap{color:var(--muted);font-size:11.5px;margin:7px 0 0}

pre.diff{margin-top:14px;background:var(--code);border:1px solid var(--line);border-radius:10px;padding:12px 14px;
 font:12px/1.6 "JetBrains Mono",monospace;overflow:auto;max-height:180px;white-space:pre-wrap}
pre.diff .add{color:#12855F}pre.diff .del{color:#C4403A}pre.diff .ctx{color:var(--muted)}pre.diff .hd{color:var(--acc)}

details.ev{margin-top:12px;border:1px solid var(--line);border-radius:10px;background:var(--card);padding:10px 12px}
details.ev summary{cursor:pointer;color:var(--muted);font-size:12.5px}
details.ev .e{margin:9px 0 0;font-size:12.5px}details.ev .lbl{color:var(--acc);margin-right:8px;font-weight:600}

.multi{margin-top:12px;border:1px solid var(--line);border-radius:12px;background:var(--card);padding:12px 14px}
.multi .mt{font-weight:600;font-size:13px;margin-bottom:6px}
.multi label{display:flex;gap:9px;align-items:flex-start;padding:7px 4px;font-size:13px;border-radius:8px;cursor:pointer}
.multi label:hover{background:var(--code)}
.multi .note{color:var(--muted);font-size:11.5px}

#holdbar{position:absolute;left:0;right:0;top:0;height:3px;background:transparent;display:none}
#holdbar.on{display:block}
#holdbar i{display:block;height:100%;width:0%;background:var(--acc);transition:width .05s linear}

textarea#remark{display:block;width:100%;margin-top:16px;background:var(--card);border:1px solid var(--line);
 border-radius:10px;color:var(--fg);padding:10px 12px;font:13px/1.6 inherit;min-height:64px;resize:vertical;
 transition:border-color .14s ease,box-shadow .14s ease}
textarea#remark::placeholder{color:#A7AEBC}
textarea#remark:focus{outline:none;border-color:var(--acc);box-shadow:0 0 0 3px rgba(61,107,255,.13)}
/* mode=text：这次要的就是一段话，输入框得有个主输入位的样子 */
body[data-mode="text"] textarea#remark{min-height:132px;border-color:var(--acc);background:var(--bg)}
body[data-mode="text"] textarea#remark::placeholder{color:#8E96A6}
.rmlabel{font-size:12px;font-weight:600;color:var(--fg);margin:18px 0 6px}

.foot{position:fixed;left:0;right:var(--sbw,0px);bottom:0;max-width:none;
 padding:12px max(28px,calc((100% - 1024px)/2));
 background:var(--foot);border-top:1px solid var(--line);display:flex;justify-content:space-between;
 gap:12px;align-items:center;backdrop-filter:blur(10px)}
.left{display:flex;gap:8px;align-items:center}
.right{display:flex;gap:10px;align-items:center;flex:none;white-space:nowrap}
button{height:34px;border:1px solid var(--line);background:var(--card);color:#41485A;border-radius:9px;
 padding:0 14px;font:13px/1 inherit;cursor:pointer;
 transition:border-color .14s ease,background .14s ease,color .14s ease,box-shadow .14s ease}
button:hover{border-color:var(--line2);background:#FBFCFD;color:var(--fg)}
button.primary{background:var(--acc);border-color:var(--acc);color:#fff;font-weight:600;padding:0 20px;
 box-shadow:0 2px 6px rgba(61,107,255,.26)}
button.primary:hover{background:var(--accH);border-color:var(--accH);color:#fff;
 box-shadow:0 4px 12px rgba(61,107,255,.32)}
button.ghost{background:transparent;color:var(--muted);border-color:transparent;padding:0 10px}
button.ghost:hover{background:var(--code);color:var(--fg)}
button:focus-visible{outline:none;box-shadow:0 0 0 3px rgba(61,107,255,.2)}

.crumb{font-size:11.5px;color:var(--muted);margin:0 0 12px;letter-spacing:.02em}
.wz{padding:14px;border:1px solid var(--line);border-radius:12px;background:var(--card);
 box-shadow:0 1px 2px rgba(16,24,40,.04)}
.wz .q{font-weight:600;margin:2px 0 10px}
/* 可视选项：颜色块和缩略图。文字选项看不出"红色和绿色哪个好"，
   所以带 color/thumb 的卡片把圆点挪到右上；顶部留出 36px 给它，
   否则圆点正好压在色块左上角，看着像没对齐的脏点。 */
.card.vis{padding-left:16px;padding-top:36px}
.card.vis:before{left:auto;right:14px;top:13px}
.card .sw{width:100%;height:44px;border-radius:8px;border:1px solid rgba(0,0,0,.07);margin-bottom:9px}
.card .th{width:100%;height:104px;object-fit:cover;border-radius:8px;margin-bottom:9px;display:block;background:#f2f3f5}
.card .rs{font-size:11.5px;color:var(--muted);margin-top:3px;line-height:1.5}
.cards.row{grid-template-columns:repeat(auto-fit,minmax(132px,1fr))}
/* 方案选择：左边列表右边大预览，五个方案扫一遍才不费劲 */
.split{display:grid;grid-template-columns:290px minmax(0,1fr);gap:14px;margin-top:6px}
.slist{display:flex;flex-direction:column;gap:8px;min-width:0}
.sitem{border:1px solid var(--line);border-radius:10px;padding:10px 12px 10px 34px;position:relative;
 background:var(--card);cursor:pointer;transition:border-color .14s ease,background .14s ease}
.sitem:hover{border-color:var(--line2)}
.sitem:before{content:"";position:absolute;left:12px;top:13px;width:14px;height:14px;border-radius:50%;
 border:1.5px solid var(--line2);background:#fff;transition:all .14s ease}
.sitem.on{border-color:var(--acc);background:var(--accent-soft)}
.sitem.on:before{border-color:var(--acc);border-width:4.5px}
.sitem .t{font-size:13px;font-weight:600;line-height:1.45}
.sitem .why{font-size:11.5px;color:var(--muted);margin-top:3px;line-height:1.5}
.sitem.on .why{color:#4a5261}
.sview{border:1px solid var(--line);border-radius:12px;background:#fff;overflow:auto;min-height:240px;max-height:560px}
.sview .htmlbox{margin:0;border:0;border-radius:0;padding:0}
.sview .htmiframe{width:100%;display:block;border:0}
.sview .ph{color:var(--muted);font-size:12.5px;padding:40px 16px;text-align:center}
@media (max-width:820px){ .split{grid-template-columns:1fr} }

/* 立场块：Ask 不只是表单，模型可以把看法摆在明面上。
   一行三列——倾向标签 / 意见正文 / 把握度三点，不抢标题的注意力。 */
.op{display:grid;grid-template-columns:auto minmax(0,1fr) auto;gap:0 10px;align-items:start;
 margin:2px 0 16px;padding:11px 14px;border-left:3px solid var(--acc);background:var(--accent-soft);
 border-radius:0 10px 10px 0}
.op .lb{font-size:11.5px;font-weight:600;color:var(--acc);white-space:nowrap;padding-top:2px;min-width:52px}
.op .tx{font-size:13.5px;line-height:1.66;color:#2a3040;white-space:pre-wrap}
.op .cf{display:inline-flex;gap:3px;padding-top:7px}
.op .cf i{display:block;width:5px;height:5px;border-radius:50%;background:#c9cfd8;transition:background .14s}
.op .cf i.on{background:var(--acc)}
.op.against{border-left-color:#D8942A;background:#FFF9EE}
.op.against .lb{color:#8F5B04}
.op.against .cf i.on{background:#D8942A}
.op.neutral{border-left-color:#C6CCD6;background:#F6F7F9}
.op.neutral .lb{color:var(--muted)}
.op.neutral .cf i.on{background:#8B93A1}

/* 评分卡：同样是表格，但每行自带"谁更好"和"差多少"，
   否则读表的人得自己在脑子里做减法。 */
.sc{margin:6px 0 4px;border:1px solid var(--line);border-radius:12px;background:var(--card);overflow:hidden}
.sc table{width:100%;border-collapse:collapse;font-size:12.8px}
.sc th,.sc td{padding:9px 12px;border-bottom:1px solid var(--line);vertical-align:top}
.sc tbody tr:last-child td{border-bottom:0}
.sc th{font-size:11.5px;font-weight:600;color:var(--muted);background:#FAFBFC;text-align:right;white-space:nowrap}
.sc th.nm,.sc td.nm{text-align:left;color:#2a3040;font-weight:500}
.sc td.num{text-align:right;font-weight:600;font-variant-numeric:tabular-nums;white-space:nowrap;color:#3a4150}
.sc td.num.best{color:var(--acc)}
.sc .u{font-size:11px;color:var(--muted);font-weight:400;margin-left:4px}
.sc .mb{display:block;width:62px;height:3px;border-radius:2px;background:#EDEFF3;margin:5px 0 0 auto;overflow:hidden}
.sc .mb i{display:block;height:3px;width:0;border-radius:2px;background:#C9D2E0}
.sc td.best .mb i{background:var(--acc)}
.sc .dl{width:92px;text-align:right}
.sc .chip{display:inline-block;font-size:11.5px;font-weight:600;padding:1px 7px;border-radius:6px;white-space:nowrap}
.sc .chip.good{color:#1F7A46;background:#E9F7EF}
.sc .chip.bad{color:#B4341F;background:#FDEDEA}
.sc .chip.flat{color:var(--muted);background:#F1F3F6}
.sc .src{margin:0;padding:8px 12px;font-size:11px;color:var(--muted);border-top:1px solid var(--line);background:#FCFCFD}
.sc .nosrc{display:inline-block;color:#8F5B04;background:#FFF4E0;border:1px solid #F7DEB4;
 border-radius:6px;padding:0 6px;font-size:10.5px;margin-left:6px}

/* 试听块：音色这东西说不清，直接听。三条轨道共用一句话，
   换的是音色不是文本，否则比的就不是音色了。 */
.adbox{margin:8px 0 6px;border:1px solid var(--line);border-radius:12px;background:var(--card);overflow:hidden}
.adscr{display:flex;gap:10px;padding:11px 14px;background:#FAFBFC;border-bottom:1px solid var(--line)}
.adscr .lb{flex:0 0 auto;font-size:11.5px;font-weight:600;color:var(--muted);padding-top:2px;min-width:52px}
.adscr .tx{font-size:13px;line-height:1.6;color:#2a3040}
.ad{display:grid;grid-template-columns:32px minmax(0,1fr) 46px;gap:0 11px;align-items:center;
 padding:10px 14px 10px 34px;border-top:1px solid var(--line);cursor:pointer;position:relative;
 transition:background .14s ease}
.ad:first-child{border-top:0}
.ad:hover{background:#FBFCFE}
.ad:before{content:"";position:absolute;left:12px;top:50%;margin-top:-7px;width:14px;height:14px;
 border-radius:50%;border:1.5px solid var(--line2);background:#fff;transition:all .14s ease}
.ad.on{background:var(--accent-soft)}
.ad.on:before{border-color:var(--acc);border-width:4.5px}
.ad audio{display:none}
.pb{width:30px;height:30px;padding:0;border:1px solid var(--line2);border-radius:50%;background:#fff;
 cursor:pointer;display:flex;align-items:center;justify-content:center;
 transition:border-color .14s ease,background .14s ease}
.pb:hover{border-color:var(--acc);background:var(--accent-soft)}
.pb i{display:block;width:0;height:0;margin-left:2px;border-left:9px solid var(--acc);
 border-top:5.5px solid transparent;border-bottom:5.5px solid transparent}
.ad.playing .pb i{width:8px;height:10px;margin-left:0;border:0;
 background:linear-gradient(90deg,var(--acc) 0 3px,transparent 3px 5px,var(--acc) 5px 8px)}
.ad .meta{min-width:0}
.ad .t{font-size:13px;font-weight:600;line-height:1.4;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.ad .t .note{font-weight:400;font-size:11.5px;color:var(--muted);margin-left:6px}
.ad .pr{display:block;height:4px;max-width:420px;border-radius:2px;background:#E9EDF3;margin-top:8px;overflow:hidden}
.ad .pr i{display:block;height:4px;width:0;border-radius:2px;background:var(--acc)}
.ad.playing .t{color:var(--acc)}
.ad .err{display:none;font-size:11.5px;color:#B4341F;margin-top:4px;line-height:1.4}
.ad .ms{font-size:11px;color:var(--muted);text-align:right;font-variant-numeric:tabular-nums}
.ad .t .long{font-weight:400;font-size:11px;color:#8A5A0B;margin-left:6px}
.ad.bad{background:#FDEDEA}
.ad.bad .err{display:block}
.ad.bad .ms{color:#B4341F}

/* 前提块：一条前提一行，右边挂"不成立会怎样" */
.asm{margin:10px 0 14px;border:1px solid var(--line);border-radius:12px;background:var(--card);overflow:hidden}
.asmhd{padding:9px 14px;font-size:11.5px;font-weight:600;color:var(--muted);background:#FAFBFC;
 border-bottom:1px solid var(--line);letter-spacing:.02em}
.asmi{padding:10px 14px 10px 32px;border-top:1px solid var(--line);position:relative}
.asmi:first-of-type{border-top:0}
.asmi:before{content:"";position:absolute;left:14px;top:16px;width:7px;height:7px;
 border-radius:2px;background:#C9D2E0}
.asmt{font-size:13px;line-height:1.55;color:#2a3040}
.asmr{margin-top:4px;font-size:11.5px;line-height:1.55;color:#7A5E24}
.asmr .k{display:inline-block;margin-right:6px;padding:0 5px;border-radius:5px;background:#FFF4E0;
 border:1px solid #F7DEB4;color:#8F5B04;font-size:10.5px}

/* 权重块：滑条 + 实时总分。数字只用来看相对高低，别当成绝对评分 */
.wgt{margin:10px 0 14px;border:1px solid var(--line);border-radius:12px;background:var(--card);
 padding:12px 14px 10px}
.wghd{font-size:11.5px;color:var(--muted);margin-bottom:10px;line-height:1.6}
.wsl{display:grid;grid-template-columns:108px minmax(0,1fr) 34px;gap:0 10px;align-items:center;margin:4px 0}
.wsl .wl{font-size:12.5px;color:#3a4150;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.wsl input[type=range]{width:100%;accent-color:var(--acc)}
.wsl .wv{font-size:11.5px;color:var(--muted);text-align:right;font-variant-numeric:tabular-nums}
.wres{margin-top:10px;border-top:1px dashed var(--line);padding-top:9px}
.wr{display:grid;grid-template-columns:108px minmax(0,1fr) 46px 96px;gap:0 10px;
 align-items:center;margin:5px 0}
.wrn{font-size:12.5px;color:#3a4150;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.wrb{display:block;height:6px;border-radius:3px;background:#EDEFF3;overflow:hidden}
.wrb i{display:block;height:6px;width:0;border-radius:3px;background:#C9D2E0;
 transition:width .16s ease}
.wrv{font-size:11.5px;color:var(--muted);text-align:right;font-variant-numeric:tabular-nums}
.wr.best .wrn,.wr.best .wrv{color:var(--acc);font-weight:600}
.wr.best .wrb i{background:var(--acc)}
.wrc{font-size:10.5px;color:var(--acc);background:var(--accent-soft);border-radius:6px;
 padding:1px 7px;white-space:nowrap}
.wrempty{font-size:12px;color:#8A5A0B}
.wnodir{margin:8px 0 0;padding:6px 10px;font-size:12px;line-height:1.6;color:#8A5A0B;
 background:#FFF7E6;border:1px solid #F7DEB4;border-radius:8px}

/* 时间线：左时间、中竖轴、右内容。轴用一条 1px 伪元素贯通，圆点压在上面 */
.tl{margin:10px 0 14px;border:1px solid var(--line);border-radius:12px;background:var(--card);
 padding:12px 16px 14px}
.tlhd{font-size:11.5px;font-weight:600;color:var(--muted);margin-bottom:10px}
.tli{display:grid;grid-template-columns:58px 18px minmax(0,1fr);gap:0 8px;position:relative}
.tlat{font-size:11px;color:var(--muted);text-align:right;padding-top:4px;
 font-variant-numeric:tabular-nums;line-height:1.5}
.tldot{position:relative}
.tldot:before{content:"";position:absolute;left:5px;top:8px;bottom:-8px;width:1px;background:var(--line)}
.tli:last-child .tldot:before{display:none}
.tldot:after{content:"";position:absolute;left:2px;top:6px;width:7px;height:7px;border-radius:50%;
 background:#fff;border:1.5px solid #C3CCDA;box-sizing:border-box}
.tli.done .tldot:after{background:#BFC8D6;border-color:#BFC8D6}
.tli.now .tldot:after{background:var(--acc);border-color:var(--acc);
 box-shadow:0 0 0 3px var(--accent-soft)}
.tlbody{padding-bottom:14px}
.tli:last-child .tlbody{padding-bottom:0}
.tlt{font-size:13px;line-height:1.55;color:#2a3040;padding-top:0}
.tli.todo .tlt{color:#6B7383}
.tli.now .tlt{font-weight:600}
.tldur{margin-left:7px;padding:0 5px;border-radius:5px;background:#F3F5F8;color:var(--muted);
 font-size:10.5px;font-weight:400;white-space:nowrap}
.tln{margin-top:2px;font-size:11.5px;line-height:1.6;color:var(--muted)}

/* 评分卡：被支配的列表头挂一枚灰标，表尾给一句能站得住的结论 */
.scdom{margin-left:6px;padding:1px 5px;border-radius:5px;background:#F1F3F7;
 color:#8A93A4;font-size:10px;font-weight:400;white-space:nowrap;vertical-align:1px}
.scnote{margin:7px 0 0;padding-top:7px;border-top:1px dashed var(--line);
 font-size:11.5px;line-height:1.65;color:#5A6478}
.scnote:before{content:"判断 · ";color:var(--muted)}

/* 前提可逐条否掉：否掉的划掉、变灰，依赖它的卡片跟着标出来 */
.asmi{padding-right:66px}
.asmo{position:absolute;right:12px;top:9px;padding:1px 8px;border-radius:6px;
 border:1px solid var(--line);background:#fff;color:#7A828F;font-size:11px;cursor:pointer}
.asmo:hover{border-color:#D9A23A;color:#8F5B04;background:#FFFBF2}
.asmi.off{background:#FFFDF7}
.asmi.off .asmt{color:#9AA2B0;text-decoration:line-through}
.asmi.off .asmr{opacity:.55}
.asmi.off .asmo{border-color:#D9A23A;color:#8F5B04;background:#FFF4E0}
.asmwarn{margin:0 0 9px;padding:6px 10px;border-radius:8px;background:#FFF4E0;
 border:1px solid #F7DEB4;color:#8F5B04;font-size:11.5px;line-height:1.55}

/* 多选：顺序号 + 上限提示 */
.multi .mcap{margin-left:8px;color:var(--muted);font-size:10.5px;font-weight:400}
.multi .ord{display:inline-block;min-width:15px;height:15px;margin-top:2px;border-radius:5px;
 background:transparent;color:transparent;font-size:10px;line-height:15px;text-align:center;
 font-weight:600;flex:0 0 auto}
.multi .ord.on{background:var(--accent-soft);color:var(--acc)}
.card.void{opacity:.55}
.card.void .cl{text-decoration:line-through;color:#8A93A4}
.card.void .cvoid,.card.void .badge{text-decoration:none}
.cvoid{margin-left:7px;padding:0 5px;border-radius:5px;background:#FFF4E0;
 border:1px solid #F7DEB4;color:#8F5B04;font-size:10px;font-weight:400;white-space:nowrap}

.blkbad{margin:10px 0;padding:9px 12px;border:1px dashed #E3C48A;border-radius:10px;
 background:#FFFBF2;font-size:12px;color:#8A5A0B;line-height:1.65}
.blkbad code{font-family:ui-monospace,Menlo,Consolas,monospace;background:#fff;
 border:1px solid #F0DFC0;border-radius:4px;padding:0 4px;font-size:11.5px}
.form .colrow{display:flex;align-items:center;gap:8px;margin-top:5px;flex-wrap:wrap}
.form .cpick{width:38px;height:30px;padding:0;border:1px solid var(--line);border-radius:6px;background:none;cursor:pointer}
.form .hex{flex:0 0 108px;font-family:ui-monospace,Menlo,Consolas,monospace}
.form .swset{display:inline-flex;gap:5px;flex-wrap:wrap}
.form .swp{width:18px;height:18px;border-radius:50%;display:inline-block;cursor:pointer;border:1px solid rgba(0,0,0,.1);transition:transform .12s}
.form .swp:hover{transform:scale(1.15)}
.form .swp.on{box-shadow:0 0 0 2px #fff,0 0 0 3.5px var(--acc)}
.wz .cards{grid-template-columns:repeat(2,1fr)}
.wz .card{padding:11px 13px 11px 38px}
.leaf{color:var(--muted);font-size:12.5px;margin-top:9px}

.imgbox{margin-top:14px;border:1px solid var(--line);border-radius:12px;background:var(--card);padding:10px;text-align:center}
img.shot{max-width:100%;max-height:380px;object-fit:contain;border-radius:8px;display:block;margin:0 auto}
.ph{margin-top:12px;border:1px dashed var(--line2);border-radius:10px;padding:14px;color:var(--muted);font-size:12px}

.cmp{display:grid;grid-template-columns:1fr 1fr;gap:12px;margin-top:14px}
.cmpside{border:1px solid var(--line);border-radius:12px;background:var(--card);padding:9px;min-width:0}
.cmplbl{font-size:11.5px;color:var(--muted);margin-bottom:7px;letter-spacing:.02em}
.cmpside.after{border-color:#BFCDFF;box-shadow:0 0 0 3px rgba(61,107,255,.06)}

.codewrap{margin-top:14px;border:1px solid var(--line);border-radius:10px;overflow:hidden;background:var(--card)}
.codetitle{font-size:11.5px;color:var(--muted);padding:8px 12px;border-bottom:1px solid var(--line);background:#FAFBFC}
pre.code{margin:0;padding:12px 12px 12px 0;font:12px/1.62 "JetBrains Mono",monospace;background:var(--code);
 white-space:pre-wrap;overflow:auto;max-height:320px}
pre.code .ln{display:block;padding-left:12px}
pre.code .ln i{display:inline-block;width:32px;text-align:right;margin-right:12px;
 color:#A7AEBC;font-style:normal;user-select:none}
pre.code .ln.hl{background:rgba(61,107,255,.07)}
pre.code.md{max-height:260px}

.htmlbox{margin-top:14px;border:1px solid var(--line);border-radius:10px;overflow:hidden;background:#fff}
.htmiframe{display:block;width:100%;border:0;background:#fff}

.md{margin-top:14px;font-size:13.5px;line-height:1.72}
.md h1,.md h2,.md h3{margin:14px 0 7px;font-size:15px;font-weight:600}
.md p{margin:7px 0}
.md ul,.md ol{margin:7px 0 7px 22px;padding:0}
.md li{margin:3px 0}
.md blockquote{margin:10px 0;padding:6px 12px;border-left:3px solid var(--acc);color:var(--muted);background:var(--code);border-radius:0 8px 8px 0}
.md hr{border:0;border-top:1px solid var(--line);margin:14px 0}
.md code{background:var(--code);border:1px solid var(--line);border-radius:5px;padding:1px 5px;font-size:12px}
.md a{color:var(--acc);text-decoration:none}.md a:hover{text-decoration:underline}

.form{margin-top:14px;border:1px solid var(--line);border-radius:12px;background:var(--card);padding:14px 16px;
 box-shadow:0 1px 2px rgba(16,24,40,.04)}
.form .ft{font-weight:600;font-size:13px;margin-bottom:10px}
.fi{display:block;padding:7px 0}
.fi .fl{display:block;font-size:12.5px;color:#41485A;font-weight:500;margin-bottom:6px}
.fi .fl b{color:#D14343;margin-left:3px}
.fi .fh{display:block;font-size:11.5px;color:var(--muted);margin-top:5px}
.fi input,.fi select,.fi textarea{width:100%;height:34px;background:var(--card);border:1px solid var(--line2);
 border-radius:8px;color:var(--fg);padding:0 10px;font:13px inherit;transition:border-color .14s ease,box-shadow .14s ease}
.fi textarea{height:auto;min-height:64px;padding:8px 10px;line-height:1.6}
.fi input[type=range]{display:inline-block;width:calc(100% - 46px);height:22px;padding:0;border:0;
 background:transparent;accent-color:var(--acc);vertical-align:middle}
.fi .rv{display:inline-block;width:42px;text-align:right;font-size:12px;color:var(--acc);
 margin:0;font-variant-numeric:tabular-nums;vertical-align:middle}
.fi input:focus,.fi textarea:focus,.fi select:focus{outline:none;border-color:var(--acc);
 box-shadow:0 0 0 3px rgba(61,107,255,.13)}
.fi input.bad,.fi textarea.bad,.fi select.bad{border-color:#D14343;box-shadow:0 0 0 3px rgba(209,67,67,.10)}
.pathrow{display:flex;gap:8px}
.pathrow input{flex:1}
.pathrow .pick{white-space:nowrap;padding:0 12px;height:34px}
ol.order{list-style:none;margin:0;padding:0}
ol.order li{border:1px solid var(--line);border-radius:8px;padding:7px 11px;margin:5px 0;
 background:var(--code);cursor:grab;font-size:12.5px}
ol.order li:hover{border-color:var(--line2);background:var(--card)}
ol.order li.dragging{opacity:.45}
ol.order li:before{content:"⋮⋮";color:#A7AEBC;margin-right:9px;letter-spacing:-2px}

/* 授权作用域：三段式，比下拉少一次点击，也比复选框更能表达"记住多久" */
.seg{display:inline-flex;align-items:center;border:1px solid var(--line);border-radius:9px;
 background:var(--code);padding:2px;gap:2px}
.seg button{height:24px;border:0;background:transparent;color:var(--muted);font-size:12px;
 padding:0 10px;border-radius:7px;box-shadow:none;font-weight:500}
.seg button:hover{background:rgba(255,255,255,.7);color:var(--fg);border-color:transparent}
.seg button.on{background:#fff;color:var(--acc);font-weight:600;box-shadow:0 1px 2px rgba(16,24,40,.12)}
.seg button:disabled{opacity:.34;cursor:not-allowed}
.seg button:disabled:hover{background:transparent;color:var(--muted)}
#scopeHint{display:none;font-size:11px;color:var(--muted);margin-right:2px;white-space:nowrap;flex:none}

/* 拒绝理由面板：渐进披露，只有真要点"拒绝"时才展开 */
#rejectBox{position:fixed;left:50%;transform:translateX(-50%);bottom:64px;width:min(560px,calc(100% - 48px));
 display:none;background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px;
 box-shadow:0 12px 34px rgba(16,24,40,.16);z-index:11}
#rejectBox.on{display:block}
/* 拒绝面板展开时，下层退到背景里：降饱和 + 不可点，避免和卡片文字糊在一起 */
body.rej #detailP,body.rej .brief,body.rej #content,body.rej #remark{opacity:.34;filter:saturate(.6);pointer-events:none;
 transition:opacity .16s ease,filter .16s ease}
body.rej #rejectBox{box-shadow:0 16px 44px rgba(16,24,40,.22)}
/* 正在写拒绝理由时，底部"提交"不该还能点出一条正常答复 */
body.rej #submitBtn,body.rej #unsureBtn{opacity:.38;pointer-events:none}
body.rej #rejectBtn{border-color:var(--line2);background:#F3F5F9;color:var(--fg)}
#rejectBox .rb-h{font-size:12.5px;font-weight:600;margin-bottom:8px;display:flex;gap:8px;align-items:baseline}
#rejectBox .rb-h span{font-weight:400;color:var(--muted);font-size:11.5px}
#rejectWhy{width:100%;min-height:62px;resize:vertical;background:var(--card);border:1px solid var(--line2);
 border-radius:8px;padding:8px 10px;font:13px/1.6 inherit;color:var(--fg)}
#rejectWhy:focus{outline:none;border-color:var(--acc);box-shadow:0 0 0 3px rgba(61,107,255,.13)}
#rejectWhy.bad{border-color:#D14343;box-shadow:0 0 0 3px rgba(209,67,67,.10)}
#rejectBox .rb-f{display:flex;justify-content:flex-end;gap:8px;margin-top:10px}
button.danger{background:#D14343;border-color:#D14343;color:#fff;font-weight:600}
button.danger:hover{background:#BC3838;border-color:#BC3838;color:#fff}

/* 改写：ACP 没有「改参数再执行」的通道，所以这里做的是「拒绝这条原命令，
   把我改的版本一起交回去」——弹窗文案必须说清楚，不能让人以为点一下就能原地替换。 */
#editBox{margin:0 0 14px;border:1px solid var(--line);border-radius:10px;background:var(--card);padding:12px 14px}
#editBox.hide{display:none}
#editBox .eb-h{font-size:12.5px;font-weight:600;margin-bottom:7px;display:flex;gap:8px;align-items:baseline;flex-wrap:wrap}
#editBox .eb-h span{font-weight:400;color:var(--muted);font-size:11.5px}
#edited{width:100%;min-height:56px;resize:vertical;background:var(--bg);border:1px solid var(--line2);
 border-radius:8px;padding:8px 10px;font:12.5px/1.6 "JetBrains Mono",ui-monospace,monospace;color:var(--fg)}
#edited:focus{outline:none;border-color:var(--acc);box-shadow:0 0 0 3px rgba(61,107,255,.13)}
#editBox .eb-f{display:flex;justify-content:flex-end;margin-top:8px}
.deadline{margin:-4px 0 14px;font-size:12px;color:var(--muted)}
.deadline b{color:#B4621F;font-weight:600}

/* 顶部剩余时间：只表达"还有多少"，不写秒数。人一动就停住，空闲久了再接着走 */
#timebar{position:fixed;left:0;top:0;right:0;height:3px;z-index:30;background:rgba(16,24,40,.055)}
#timebar i{display:block;height:100%;width:100%;background:#3BA55D;
 transition:width .5s linear,background-color .6s linear}
#timebar.paused i{opacity:.45}

.warn{margin:0 0 16px;border:1px solid #F2D9A8;border-left:3px solid #E0A32E;border-radius:8px;
 background:#FFF8EA;padding:9px 12px;font-size:12.5px;color:#8A5A00}
.warn b{color:#6E4700}
#tip{position:fixed;left:50%;transform:translateX(-50%);bottom:76px;background:#2B3140;color:#fff;
 font-size:12.5px;padding:8px 14px;border-radius:9px;display:none;z-index:9;box-shadow:0 6px 20px rgba(16,24,40,.22)}
#tip.on{display:block}
#revokeBox{position:fixed;left:50%;transform:translateX(-50%);bottom:76px;display:none;align-items:center;
 gap:4px;background:var(--card);border:1px solid var(--line);border-radius:10px;padding:4px 6px 4px 14px;
 box-shadow:0 8px 24px rgba(16,24,40,.14);font-size:12.5px;color:var(--fg);z-index:10;overflow:hidden}
#revokeBox.on{display:flex}
#revokeBox button{height:26px;padding:0 10px;color:var(--acc);font-weight:600}
#revokeBox button:hover{background:var(--accent-soft);color:var(--accH)}
#revokeProg{position:absolute;left:0;bottom:0;height:2px;width:100%;background:var(--acc);
 transform-origin:left center;transition:transform .1s linear}

/* 已提交：整页降饱和 + 不可点，别让人以为卡住了 */
body.done .sub,body.done .brief,body.done #content,body.done #remark{opacity:.42;pointer-events:none;
 filter:saturate(.55);transition:opacity .18s ease}
body.done .foot .left,body.done .foot .right *{pointer-events:none}
body.done .foot .left{opacity:.45}
body.done .seg,body.done #submitBtn{opacity:.5}
body.done #scopeSeg{pointer-events:none}

::-webkit-scrollbar{width:10px;height:10px}
::-webkit-scrollbar-thumb{background:#D7DBE3;border-radius:6px;border:2px solid var(--bg)}
::-webkit-scrollbar-thumb:hover{background:#C2C8D4}
::-webkit-scrollbar-track{background:transparent}
__THEMEPOLISH__
__THEMEEXTRA__
</style></head><body data-level="__LEVEL__" data-mode="__MODE__"><div id="timebar"><i></i></div><div id="page">
<h1__H1ATTR__>__HEADLINE__ __LEVELBADGE__</h1><p class="sub__SUBCLASS__" id="detailP">__DETAIL__</p>__MOREBTN__<!--STANCE-->
<div class="deadline">__DEADLINEHTML__</div>
__BRIEF__
__CONFLICT__
<div id="content">__BLOCKS__</div>
<div id="editBox"__EDITHIDDEN__>
  <div class="eb-h">改一下再执行<span>原命令会被拒绝；下面这行连同拒绝一起交回去，让 agent 按新的来</span></div>
  <textarea id="edited" spellcheck="false">__DRAFT__</textarea>
  <div class="eb-f"><button class="ghost" id="editGo">改为这个再执行</button></div>
</div>
__REMARK__
<div id="rejectBox">
  <div class="rb-h">拒绝理由<span>这句会原样交给 agent，它据此换做法</span></div>
  <textarea id="rejectWhy" placeholder="例如：这个目录不能动，改到 /tmp 下重来"></textarea>
  <div class="rb-f"><button class="ghost" id="rejectBack">算了</button><button class="danger" id="rejectGo">确认拒绝</button></div>
</div>
<div id="tip"></div>
<div id="revokeBox"><span id="revokeTxt">已提交</span><button id="revokeBtn" class="ghost">撤销</button><i id="revokeProg"></i></div>
</div><!-- /page -->
<div class="foot">
  <div class="left">
    <button class="ghost" onclick="submit('cancel')">取消</button>
    __UNSUREBTN__
    <button id="rejectBtn" class="ghost">拒绝并说明</button>
  </div>
  <div class="right">
    <button id="wzBack" class="ghost" style="display:none" onclick="wzBack()">上一步</button>
    <div class="seg" id="scopeSeg" title="这条决定管多久">
      <button data-scope="once" class="on">仅这一次</button>
      <button data-scope="session">本任务内不再问</button>
    </div>
    <span id="scopeHint">托盘可撤销</span>
    <div id="holdbar"><i></i></div>
    <button id="submitBtn" class="primary">提交</button>
  </div>
</div>
<script>
// 有滚动条时视口比窗口窄 10px，固定底栏要跟着收，否则右边比正文多出一截
function syncSbw(){
  var w = window.innerWidth - document.documentElement.clientWidth;
  document.documentElement.style.setProperty('--sbw', (w > 0 ? w : 0) + 'px');
}
syncSbw(); addEventListener('resize', syncSbw);
var KEY = "__KEYVAL__";
var REMEMBERABLE = __REMEMBERABLE__;
var SCOPE = 'once';
var chosen = null;

// ---- 顶部剩余时间条 ----
// 权威状态在守护进程里（job 临时目录的 state.json），宿主每 500ms 读一次推过来；
// 这里只负责画，并且用 CSS 过渡把两次采样之间补平滑，所以不会一格一格跳。
var TB_TOTAL = __TBTOTAL__, TB_REMAIN = __TBTOTAL__, TB_PAUSED = false, TB_TS = Date.now();
function tbPaint(){
  var r = TB_PAUSED ? TB_REMAIN : Math.max(0, TB_REMAIN - (Date.now() - TB_TS));
  var pct = TB_TOTAL > 0 ? Math.max(0, Math.min(1, r / TB_TOTAL)) : 0;
  var bar = document.getElementById('timebar');
  if (!bar || !bar.firstChild) return;
  var fill = bar.firstChild;
  // 冻结就钉住：过渡会把宽度从上一帧继续往目标滑，看起来像"点了还在走"。
  fill.style.transition = TB_PAUSED ? 'none' : '';
  fill.style.width = (pct * 100).toFixed(1) + '%';
  fill.style.backgroundColor = pct > .5 ? '#3BA55D' : (pct > .22 ? '#E0A32E' : '#D64545');
  bar.classList.toggle('paused', TB_PAUSED);
}
function setTimeBar(remainMs, totalMs, paused){
  if (totalMs > 0) TB_TOTAL = totalMs;
  TB_REMAIN = remainMs; TB_PAUSED = !!paused; TB_TS = Date.now();
  tbPaint();
}
setInterval(tbPaint, 200);

// 人动过就告诉宿主：点、敲、把焦点放进输入框都算；鼠标划过不算——
// 否则一个恰好停在窗口上的光标就能把兜底废掉。
(function(){
  var last = 0;
  function mark(){
    var n = Date.now(); if (n - last < 800) return; last = n;
    try { if (window.gateway && gateway.engaged) gateway.engaged(); } catch(e) {}
  }
  // WebEngine 里 pointerdown 不一定合成（老内核只发 mouse 事件），三种都挂上
  addEventListener('pointerdown', mark, true);
  addEventListener('mousedown', mark, true);
  addEventListener('touchstart', mark, true);
  addEventListener('keydown', mark, true);
  addEventListener('input', mark, true);
  addEventListener('focusin', mark, true);
})();
function pick(el, id){ document.querySelectorAll('.card').forEach(function(c){c.classList.remove('on')});
  el.classList.add('on'); chosen = id; }
// 内联 onclick 在 WebEngine 里不一定可靠（转义、CSP 都可能拦），
// 改成事件委托，DOM 结构不受影响，也少一层字符串拼接。
document.addEventListener('click', function(e){
  var c = e.target.closest ? e.target.closest('.card') : null;
  if (c && c.dataset.choice !== undefined) pick(c, c.dataset.choice);
});
// 分栏方案卡：点左边换右边，不滚动、不对号
document.addEventListener('click', function(e){
  var it = e.target.closest ? e.target.closest('.sitem') : null;
  if (!it) return;
  var root = it.closest('.split'); if (!root) return;
  root.querySelectorAll('.sitem').forEach(function(x){ x.classList.remove('on'); });
  it.classList.add('on');
  root.querySelectorAll('.spanel').forEach(function(x){ x.style.display = 'none'; });
  var p = root.querySelector(".spanel[data-id='" + it.dataset.choice + "']");
  if (p) p.style.display = '';
  chosen = it.dataset.choice;
});
// 试听：播放键只放音，点行才选中。两件事分开，否则"我听完了"和"我选它"
// 会被一次点击同时触发。互斥播放必须做——两条同时响就分不出是谁。
function adRow(id){ return document.querySelector(".ad[data-id='" + id + "']"); }
function adFail(row){
  if (!row) return;
  row.classList.add('bad'); row.classList.remove('playing');
  var m = row.querySelector('.ms'); if (m) m.textContent = '—';
}
function adStopAll(keep){
  document.querySelectorAll('.ad').forEach(function(r){
    if (keep && r.dataset.id === keep) return;
    var a = r.querySelector('audio');
    if (a) { a.pause(); try { a.currentTime = 0; } catch(e){} }
    r.classList.remove('playing');
    var b = r.querySelector('.pr i'); if (b) b.style.width = '0%';
  });
}
function adToggle(id){
  var row = adRow(id); if (!row) return;
  var a = row.querySelector('audio'); if (!a) { adFail(row); return; }
  if (!a.paused) { a.pause(); row.classList.remove('playing'); return; }
  adStopAll(id);
  var pr = a.play();
  if (pr && pr.catch) pr.catch(function(){ adFail(row); });
  row.classList.add('playing');
}
function adSelect(row){
  if (!row) return;
  document.querySelectorAll('.ad').forEach(function(x){ x.classList.remove('on'); });
  row.classList.add('on'); chosen = row.dataset.choice;
}
document.addEventListener('click', function(e){
  var b = e.target.closest ? e.target.closest('.pb') : null;
  if (b) { e.preventDefault(); e.stopPropagation(); adToggle(b.dataset.aud); return; }
  var r = e.target.closest ? e.target.closest('.ad') : null;
  if (!r) return;
  adSelect(r);
});
function fmtT(s){ var m = Math.floor(s/60), x = Math.floor(s%60); return m + ':' + (x<10?'0':'') + x; }
document.querySelectorAll('.ad audio').forEach(function(a){
  var row = a.closest('.ad');
  a.addEventListener('loadedmetadata', function(){
    if (!isFinite(a.duration)) return;
    var m = row.querySelector('.ms'); if (m) m.textContent = fmtT(a.duration);
    // 超过 8 秒提一句：base64 内联的体积是线性涨的，六条 30 秒能撑到十几 MB
    if (a.duration > 8) {
      var t = row.querySelector('.t');
      if (t && !t.querySelector('.long')) {
        var sp = document.createElement('span');
        sp.className = 'long';
        sp.textContent = '（' + fmtT(a.duration) + '，建议裁到 8 秒内）';
        t.appendChild(sp);
      }
    }
  });
  a.addEventListener('timeupdate', function(){
    var b = row.querySelector('.pr i');
    if (b && isFinite(a.duration) && a.duration > 0)
      b.style.width = (a.currentTime / a.duration * 100).toFixed(1) + '%';
  });
  a.addEventListener('ended', function(){
    row.classList.remove('playing');
    var b = row.querySelector('.pr i'); if (b) b.style.width = '0%';
  });
  a.addEventListener('error', function(){ adFail(row); });
});
// 权重：只在浏览器里算，不落盘。归一化用每行 min/max，方向看 better；
// 权重为 0 的维度直接不参与，全 0 就不给总分——比给个 0/0 的假分数老实。
function escH(x){ return String(x).replace(/[&<>"']/g, function(c){
  return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]; }); }
function wRecalc(box){
  var d; try { d = JSON.parse(box.dataset.w); } catch(e){ return; }
  var cols = d.c || [], rows = d.r || [];
  var sl = box.querySelectorAll('.wsl input');
  var vs = box.querySelectorAll('.wsl .wv');
  var n = cols.length, acc = new Array(n), wsum = 0, i, k;
  for (k = 0; k < n; k++) acc[k] = 0;
  for (i = 0; i < rows.length; i++){
    var w = Number(sl[i] ? sl[i].value : 0);
    if (vs[i]) vs[i].textContent = w;
    if (!(w > 0)) continue;
    // 方向不明就不参与：按某个方向猜一个，等于把总分算反还不报错
    if (rows[i].b !== 'higher' && rows[i].b !== 'lower') continue;
    var v = rows[i].v || [];
    var mn = Math.min.apply(null, v), mx = Math.max.apply(null, v), span = mx - mn;
    for (k = 0; k < n; k++){
      var nv = (span === 0) ? 1 : (rows[i].b === 'higher' ? (v[k]-mn)/span : (mx-v[k])/span);
      acc[k] += w * nv;
    }
    wsum += w;
  }
  var res = [];
  for (k = 0; k < n; k++) res[k] = wsum > 0 ? acc[k]/wsum : 0;
  var best = 0, mx2 = -1;
  // 这里以前只记了分数、忘了记下标，于是「首选」永远挂在第一列——
  // 分数算对了，奖牌发错了人。比算错更难发现，因为数字看着没毛病。
  for (k = 0; k < n; k++) if (res[k] > mx2) { mx2 = res[k]; best = k; }
  var ties = 0;
  for (k = 0; k < n; k++) if (Math.abs(res[k] - mx2) < 1e-9) ties++;
  if (ties > 1) best = -1;   // 并列第一就不硬指一个，别替用户做决定
  var out = '';
  if (wsum <= 0) out = '<div class="wrempty">权重全为 0，算不出总分</div>';
  else {
    for (k = 0; k < n; k++){
      out += '<div class="wr' + (k === best ? ' best' : '') + '">'
           +   '<span class="wrn">' + escH(cols[k]) + '</span>'
           +   '<span class="wrb"><i style="width:' + Math.round(res[k]*100) + '%"></i></span>'
           +   '<span class="wrv">' + res[k].toFixed(2) + '</span>'
           +   '<span class="wrc">' + (k === best ? '按这个权重首选' : '') + '</span>'
           + '</div>';
    }
  }
  var target = box.querySelector('.wres');
  if (target) target.innerHTML = out;
}
document.querySelectorAll('.wgt').forEach(function(box){
  wRecalc(box);
  Array.prototype.forEach.call(box.querySelectorAll('.wsl input'), function(inp){
    inp.addEventListener('input', function(){ wRecalc(box); });
    inp.addEventListener('change', function(){ wRecalc(box); });
  });
});
// 前提否决：只影响显示和回传，不拦提交——人可以否掉前提还照样选某一项
function asmSync(){
  var off = [];
  document.querySelectorAll('.asmi').forEach(function(d){
    var cb = d.querySelector('.asmcb');
    if (!cb) return;
    d.classList.toggle('off', cb.checked);
    var b = d.querySelector('.asmo');
    if (b) b.textContent = cb.checked ? '撤销' : '否掉';
    if (cb.checked) off.push(d.dataset.i);
  });
  var w = document.querySelector('.asmwarn');
  if (w){
    if (off.length){
      w.hidden = false;
      w.textContent = '你否掉了 ' + off.length + ' 条前提（第 ' + off.join('、') + ' 条）——靠它们成立的选择需要重做。';
    } else w.hidden = true;
  }
  document.querySelectorAll('.card[data-needs]').forEach(function(c){
    var hit = c.dataset.needs.split(',').some(function(k){ return off.indexOf(k) >= 0; });
    c.classList.toggle('void', hit);
    var tag = c.querySelector('.cvoid');
    if (tag) tag.hidden = !hit;
  });
}
document.querySelectorAll('.asmo').forEach(function(b){
  b.addEventListener('click', function(ev){
    ev.stopPropagation();
    var box = b.closest ? b.closest('.asmi') : null;
    if (!box) return;
    var cb = box.querySelector('.asmcb');
    if (!cb) return;
    cb.checked = !cb.checked;
    asmSync();
  });
});
if (document.querySelector('.asmi')) asmSync();

// 多选：卡上限 + 按点击先后编号
function multiSync(box){
  var cap = Number(box.dataset.max || 0);
  var boxes = Array.prototype.slice.call(box.querySelectorAll('input[type=checkbox]'));
  var on = boxes.filter(function(x){ return x.checked; });
  if (cap > 0 && on.length > cap){
    on[on.length - 1].checked = false;
    on = boxes.filter(function(x){ return x.checked; });
    if (typeof showTip === 'function') showTip('最多选 ' + cap + ' 个');
  }
  boxes.forEach(function(x){ x.dataset.ord = ''; });
  on.forEach(function(x, i){ x.dataset.ord = String(i + 1); });
  box.querySelectorAll('label').forEach(function(l){
    var inp = l.querySelector('input'), o = l.querySelector('.ord');
    if (!inp || !o) return;
    o.textContent = inp.checked ? inp.dataset.ord : '';
    o.classList.toggle('on', !!inp.checked);
  });
}
document.querySelectorAll('.multi').forEach(function(box){
  box.addEventListener('change', function(){ multiSync(box); });
  multiSync(box);
});
var LVL = document.body.dataset.level || 'L1';
var submitBtn = document.getElementById('submitBtn');
var holdTimer = null, holdStart = 0, HOLD_MS = 1200;
function holdBegin(e){
  if (LVL !== 'L3') return;
  e.preventDefault();
  holdStart = Date.now();
  document.getElementById('holdbar').classList.add('on');
  holdTimer = setInterval(function(){
    var p = Math.min(1, (Date.now()-holdStart)/HOLD_MS);
    document.querySelector('#holdbar i').style.width = (p*100)+'%';
    if (p >= 1) { holdEnd(false); submit('click'); }
  }, 30);
}
function holdEnd(cancel){
  if (holdTimer) { clearInterval(holdTimer); holdTimer = null; }
  var bar = document.getElementById('holdbar');
  if (!bar) return;
  bar.classList.remove('on');
  if (cancel !== true) document.querySelector('#holdbar i').style.width = '0%';
}
if (LVL === 'L3') {
  submitBtn.textContent = '按住 1.2 秒确认';
  submitBtn.addEventListener('mousedown', holdBegin);
  submitBtn.addEventListener('touchstart', holdBegin, {passive:false});
  ['mouseup','mouseleave','touchend','touchcancel'].forEach(function(ev){
    submitBtn.addEventListener(ev, function(){ holdEnd(false); });
  });
} else {
  submitBtn.addEventListener('click', function(){ submit('click'); });
}
var unsureBtn = document.getElementById('unsureBtn');
if (unsureBtn) unsureBtn.addEventListener('click', function(){ submit('unsure', true); });
var editGo = document.getElementById('editGo');
if (editGo) editGo.addEventListener('click', function(){ submit('edit'); });
// 颜色控件：色板和取色器、hex 输入三者互相同步。只有 hex 带 data-name，
// 提交时取的是它，所以两边都得把值写进去。
function syncSwp(row){
  var hex = row.querySelector('.hex'); if (!hex) return;
  var v = (hex.value || '').toLowerCase();
  var ps = row.querySelectorAll('.swp');
  for (var i = 0; i < ps.length; i++)
    ps[i].classList.toggle('on', (ps[i].dataset.c || '').toLowerCase() === v);
}
document.addEventListener('input', function(e){
  var el = e.target;
  if (el.classList && el.classList.contains('cpick')) {
    var hex = el.parentNode.querySelector('.hex');
    if (hex) { hex.value = el.value; syncSwp(el.parentNode); }
  } else if (el.classList && el.classList.contains('hex')) {
    var row = el.parentNode, cp = row.querySelector('.cpick');
    if (cp && /^#[0-9a-fA-F]{6}$/.test(el.value)) cp.value = el.value;
    syncSwp(row);
  }
});
document.addEventListener('click', function(e){
  var el = e.target;
  if (!el.classList || !el.classList.contains('swp')) return;
  var row = el.closest('.colrow'); if (!row) return;
  var hex = row.querySelector('.hex'), cp = row.querySelector('.cpick');
  if (hex) hex.value = el.dataset.c;
  if (cp) cp.value = el.dataset.c;
  syncSwp(row);
});
document.querySelectorAll('.colrow').forEach(syncSwp);

function collectValues(){
  var vals = {};
  var nodes = document.querySelectorAll('[data-name]');
  for (var i=0;i<nodes.length;i++){
    var el = nodes[i], n = el.dataset.name, t = el.dataset.type;
    if (el.tagName === 'OL'){
      vals[n] = Array.prototype.slice.call(el.children).map(function(li){ return li.dataset.v; });
    } else if (t === 'check'){
      if (el.checked) vals[n] = true;   // 没勾就不出现在 values 里
    } else if (t === 'number' || t === 'range'){
      vals[n] = el.value === '' ? null : Number(el.value);
    } else if (t === 'secret'){
      // 输入框里遮挡是为了防肩窥；回传就是给调用方的，再套一层 *** 只是把功能弄坏。
      // 以前回固定 ***，另存一份明文在 window 上却没人读——等于既不给值也不给安全。
      vals[n] = el.value;
    } else {
      vals[n] = el.value;
    }
  }
  return vals;
}
function showTip(msg){
  var t = document.getElementById('tip');
  if (!t) return;
  t.textContent = msg; t.classList.add('on');
  clearTimeout(window.__tipT);
  window.__tipT = setTimeout(function(){ t.classList.remove('on'); }, 2600);
}
function validate(){
  var bad = null, nodes = document.querySelectorAll('[data-name]');
  for (var i=0;i<nodes.length;i++){
    var el = nodes[i]; el.classList.remove('bad');
    if (el.tagName === 'OL') continue;
    var t = el.dataset.type, v = el.value, err = '';
    if (el.dataset.required === '1' && !String(v||'').trim()) err = '必填';
    else if (el.dataset.pattern && String(v||'').trim() &&
             !(new RegExp('^(?:' + el.dataset.pattern + ')$')).test(v)) err = '格式不对';
    else if ((t === 'number' || t === 'range') && v !== ''){
      var n = Number(v);
      if (isNaN(n)) err = '要填数字';
      else if (el.min !== '' && n < Number(el.min)) err = '不能小于 ' + el.min;
      else if (el.max !== '' && n > Number(el.max)) err = '不能大于 ' + el.max;
    }
    if (err){ el.classList.add('bad'); if (!bad) bad = {el: el, err: err}; }
  }
  if (bad){
    try { bad.el.scrollIntoView({block:'center'}); } catch(e){}
    bad.el.focus();
    showTip('这一项有问题：' + bad.err);
    return false;
  }
  return true;
}
function submit(via, unsure){
  if (window.__sent) return;
  var eb = document.getElementById('editBox'), editEl = document.getElementById('edited');
  var editedTxt = (eb && !eb.classList.contains('hide') && editEl) ? editEl.value.trim() : '';
  if (via === 'edit' && !editedTxt) { showTip('先把要执行的版本写完整'); return; }
  if (via === 'click' && !validate()) return;
  var reason = String(window.__rejectReason || '').trim();
  if (via === 'reject' && !reason) return;
  // mode=text：主输入位是空的时候就别当成"答完了"，否则回传一个空答案
  if (document.body.dataset.mode === 'text' && (via === 'click' || via === 'edit')) {
    var rEl = document.getElementById('remark');
    if (rEl && !String(rEl.value || '').trim() && !chosen) {
      rEl.focus(); showTip('还没写回答'); return;
    }
  }
  if (via === 'edit') reason = '用户改写了这一步，请按这个版本执行：' + editedTxt;
  window.__sent = true;
  // 「我不确定」不是一种选择。点它之前可能已经选过卡片、勾过多选，
  // 那些都得清掉：否则回传里 choice=a + unsure=true，谁来读都只能猜，
  // 而猜错的方向（把 a 当成用户选的）代价最大。
  var isUnsure = !!unsure;
  var picks = isUnsure ? [] : Array.prototype.slice.call(document.querySelectorAll('.multi input:checked'))
                 .sort(function(a,b){ return (Number(a.dataset.ord)||0) - (Number(b.dataset.ord)||0); })
                 .map(function(x){ return x.dataset.pick; });
  var d = {choice: ((via === 'edit' || isUnsure) ? '' : (chosen||'')), custom: document.getElementById('remark').value,
           edited: via === 'edit' ? editedTxt : '',
           picks: picks, unsure: isUnsure, values: collectValues(),
           scope: ((via === 'edit' || isUnsure) ? 'once' : SCOPE),
           event: (via === 'reject' || via === 'edit' ? 'reject' : 'answer'),
           reject_reason: (via === 'reject' || via === 'edit') ? reason : '',
           via: via, path: (window.wzPath||[]), leaf: (window.wzLeaf||'')};
  if (window.gateway && window.gateway.submit) {
    document.body.classList.add('done');   // 明确"已生效"，别让人以为卡住
    gateway.submit(JSON.stringify(d));
    // QWebChannel 的方法是异步回调式，返回值不是数字
    try {
      gateway.graceMs(function(ms){ if (ms > 0) armRevoke(ms); });
    } catch(e) {}
  }
  else { document.title = 'ASK:' + encodeURIComponent(JSON.stringify(d)); }
}
function armRevoke(grace){
  var box = document.getElementById('revokeBox'), txt = document.getElementById('revokeTxt'),
      btn = document.getElementById('revokeBtn'), prog = document.getElementById('revokeProg');
  if (!box) return;
  var total = Math.max(1, Math.round(grace/100)), left = total, held = false;
  function paint(){
    txt.textContent = held ? '暂停中 · 移开继续' : ('已提交 · ' + Math.ceil(left/10) + ' 秒内可撤销');
    if (prog) prog.style.transform = 'scaleX(' + (left/total) + ')';
  }
  paint(); box.classList.add('on');
  var t = setInterval(function(){
    if (held) return;
    left--;
    if (left <= 0) { clearInterval(t); return; }
    paint();
  }, 100);
  // 正在读的人不该被计时器抢走：悬停或聚焦即暂停真倒计时（不只是文字暂停）
  function setHold(on){
    if (held === on) return;
    held = on; paint();
    try { gateway.hold(on, function(){}); } catch(e) {}
  }
  box.addEventListener('mouseenter', function(){ setHold(true); });
  box.addEventListener('mouseleave', function(){ setHold(false); });
  btn.addEventListener('focus', function(){ setHold(true); });
  btn.addEventListener('blur', function(){ setHold(false); });
  btn.onclick = function(){
    clearInterval(t);
    box.classList.remove('on');
    setHold(false);
    try {
      gateway.revoke(function(ok){
        if (!ok) { showTip('撤销窗口已过，答案已经发出'); return; }
        window.__sent = false;                            // 允许改完再提
        document.body.classList.remove('done');           // 回到可编辑状态
        showTip('已撤销，可以改完再提交');
      });
    } catch(e) { showTip('撤销失败'); }
  };
}

// ---- 表单增强：range 数值、路径浏览、拖拽排序 ----
document.addEventListener('input', function(e){
  var el = e.target;
  if (el && el.dataset && el.dataset.type === 'range'){
    var o = el.parentNode && el.parentNode.querySelector('.rv');
    if (o) o.textContent = el.value;
  }
});
document.addEventListener('click', function(e){
  var b = e.target.closest && e.target.closest('button.pick');
  if (!b) return;
  var row = b.parentNode, inp = row && row.querySelector('input');
  if (!inp) return;
  if (window.gateway && window.gateway.pickPath){
    gateway.pickPath(b.dataset.mode, function(p){ if (p) inp.value = p; });
  } else { showTip('当前环境没有文件选择器，请手填路径'); }
});
(function(){
  var dragEl = null;
  document.addEventListener('dragstart', function(e){
    var li = e.target.closest && e.target.closest('ol.order li');
    if (!li) return; dragEl = li; li.classList.add('dragging');
    try { e.dataTransfer.effectAllowed = 'move'; e.dataTransfer.setData('text/plain',''); } catch(x){}
  });
  document.addEventListener('dragend', function(){ if (dragEl) dragEl.classList.remove('dragging'); dragEl = null; });
  document.addEventListener('dragover', function(e){
    var over = e.target.closest && e.target.closest('ol.order li');
    if (!over || !dragEl || over === dragEl) return;
    e.preventDefault();
    var box = over.getBoundingClientRect();
    var after = (e.clientY - box.top) > box.height / 2;
    over.parentNode.insertBefore(dragEl, after ? over.nextSibling : over);
  });
})();

// ---- 键盘：1-9 直选、↑↓ 换选、Enter 提交、Esc 取消 ----
(function(){
  var sel = -1;
  function cards(){ return Array.prototype.slice.call(document.querySelectorAll('#content .card')); }
  // 试听块是"选择 + 播放"两件事，鼠标拆成了两下，键盘也一样拆：
  // 数字键选、空格放/停，Enter 还是提交。否则打完字按空格会滚页面。
  function ads(){ return Array.prototype.slice.call(document.querySelectorAll('.ad')); }
  function adMark(i){
    var as = ads(); if (!as.length) return;
    if (i < 0) i = 0; if (i >= as.length) i = as.length - 1;
    adSelect(as[i]); sel = i;
    try { as[i].scrollIntoView({block:'nearest'}); } catch(e){}
  }
  function mark(i){
    var cs = cards(); if (!cs.length) return;
    if (i < 0) i = 0; if (i >= cs.length) i = cs.length - 1;
    cs.forEach(function(c){ c.classList.remove('on'); });
    cs[i].classList.add('on'); chosen = cs[i].dataset.choice || chosen;
    sel = i;
    try { cs[i].scrollIntoView({block:'nearest'}); } catch(e){}
  }
  document.addEventListener('keydown', function(e){
    var tag = (e.target && e.target.tagName) || '';
    var editing = tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT';
    if (e.key === 'Escape'){ e.preventDefault();
      if (window.__closeReject && window.__closeReject()) return;
      submit('cancel'); return; }
    if (editing) return;
    // L3 的确认强度是"按住 1.2 秒"。键盘曾经一按 Enter 就直连提交，
    // 等于高危确认在键盘上被整个跳过——所以这里也要按住：keydown 起计时，
    // keyup 取消，跟鼠标同一条 holdBegin/holdEnd。
    if (e.key === 'Enter'){
      e.preventDefault();
      if (LVL === 'L3'){ if (!e.repeat) holdBegin(e); return; }
      submit('click'); return;
    }
    var hasAd = ads().length > 0;
    if (e.key === ' ' || e.key === 'Spacebar' || e.code === 'Space'){
      if (!hasAd) return;
      e.preventDefault();
      var cur = document.querySelector('.ad.on') || ads()[0];
      if (cur) adToggle(cur.dataset.id);
      return;
    }
    if (e.key >= '1' && e.key <= '9'){
      var as = ads(), j = Number(e.key) - 1;
      if (as.length){ if (as[j]) adMark(j); return; }
      var cs = cards(), i = Number(e.key) - 1;
      if (cs[i]){ cs[i].click(); mark(i); }
      return;
    }
    if (e.key === 'ArrowDown' || e.key === 'ArrowUp'){
      e.preventDefault();
      if (hasAd) adMark((document.querySelector('.ad.on') ? Array.prototype.indexOf.call(ads(), document.querySelector('.ad.on')) : -1) + (e.key === 'ArrowDown' ? 1 : -1));
      else mark(sel + (e.key === 'ArrowDown' ? 1 : -1));
    }
  });
  // 抬手就放弃：按住到 1.2 秒才算数
  document.addEventListener('keyup', function(e){
    if (e.key === 'Enter' && LVL === 'L3') holdEnd(false);
  });
})();
// ---- 授权作用域：仅这一次 / 本次会话 / 永远 ----
// 默认值按风险给：低风险默认"本次会话"（少打扰），中高风险默认"仅这一次"（不替用户做主）。
// L3 不给记住的余地——高危操作每次都得问，这正是它存在的意义。
(function(){
  var seg = document.getElementById('scopeSeg'), hint = document.getElementById('scopeHint');
  if (!seg) return;
  // 三道闸：没有决策点标识（key）、高危强制确认（L3）、调用方声明不可记（rememberable:false）
  // —— 任何一种都不该让"记住"这个选项出现在界面上，给了就是假承诺。
  if (!KEY || LVL === 'L3' || !REMEMBERABLE) { seg.style.display = 'none'; return; }
  function setScope(s){
    SCOPE = s;
    Array.prototype.forEach.call(seg.querySelectorAll('button'), function(b){
      b.classList.toggle('on', b.dataset.scope === s);
    });
    if (hint) hint.style.display = (s === 'session') ? 'inline' : 'none';
  }
  Array.prototype.forEach.call(seg.querySelectorAll('button'), function(b){
    b.addEventListener('click', function(){ if (!b.disabled) setScope(b.dataset.scope); });
  });
  setScope('once');   // 默认一次性：记住是用户的决定，不是系统的默认
})();

// ---- 拒绝：必须给理由，理由原样回流给 agent ----
(function(){
  var box = document.getElementById('rejectBox'), why = document.getElementById('rejectWhy'),
      btn = document.getElementById('rejectBtn');
  if (!box || !btn) return;
  window.__rejectReason = '';
  function open(){ box.classList.add('on'); document.body.classList.add('rej'); why.classList.remove('bad'); why.focus(); }
  function close(){ box.classList.remove('on'); document.body.classList.remove('rej'); }
  btn.addEventListener('click', open);
  document.getElementById('rejectBack').addEventListener('click', close);
  document.getElementById('rejectGo').addEventListener('click', function(){
    var v = (why.value || '').trim();
    if (!v) {
      why.classList.add('bad');
      showTip('写一句理由，agent 才知道下一步怎么改');
      why.focus();
      return;
    }
    window.__rejectReason = v;
    close();
    submit('reject');
  });
  // 记到 window 上，Esc 时先关面板、再谈取消
  window.__closeReject = function(){ if (box.classList.contains('on')) { close(); return true; } return false; };
})();

// ---- 树状向导：nodes = {id:{q, options:[{id,label,consequence,next}]}} ----
var WZ = __WIZARDS__;      // 数组；本期只渲染第一个
var wzPath = [], wzLeaf = '', wzNode = '';
window.wzPath = wzPath;
function renderWz(){
  var box = document.getElementById('wizardBox');
  if (!WZ.length) return;
  var w = WZ[0], node = WZ.length && wzNode ? wzNode : (w.root||'');
  if (!node) {
    // 没有显式 root：取 steps 里第一个
    node = (w.steps && w.steps[0] && w.steps[0].id) || '';
  }
  var n = (w.nodes||{})[node];
  if (!n) { box.innerHTML = ''; return; }
  wzNode = node;
  var crumb = wzPath.length ? ('第 ' + (wzPath.length+1) + ' 步 · ' + wzPath.join(' → ')) : '第 1 步';
  var html = '<div class="wz"><div class="crumb">'+crumb+'</div><div class="q"></div><div class="cards">';
  (n.options||[]).forEach(function(o){
    html += '<div class="card" data-wz="'+o.id+'" onclick="wzPick(\''+o.id+'\',\''+(o.next||'')+'\')">'
         +  '<div class="t"></div><div class="why"></div></div>';
  });
  html += '</div></div>';
  box.innerHTML = html;
  box.querySelector('.q').textContent = n.q || '';
  var cards = box.querySelectorAll('[data-wz]');
  (n.options||[]).forEach(function(o,i){
    cards[i].querySelector('.t').textContent = o.label || o.id;
    cards[i].querySelector('.why').textContent = o.consequence || '';
  });
  document.getElementById('wzBack').style.display = wzPath.length ? 'inline-block' : 'none';
}
function wzPick(id, next){
  wzPath.push(id);
  if (next && WZ[0].nodes && WZ[0].nodes[next]) { wzNode = next; renderWz(); return; }
  // 叶子
  wzLeaf = id;
  var box = document.getElementById('wizardBox');
  box.innerHTML = '<div class="wz"><div class="crumb">已完成</div><div class="q"></div>'
                + '<div class="leaf"></div></div>';
  box.querySelector('.q').textContent = '选择：' + wzPath.join(' → ');
  var leaf = (WZ[0].nodes||{})[wzNode] && (WZ[0].nodes[wzNode].options||[]).find(function(o){return o.id===id;});
  box.querySelector('.leaf').textContent = (leaf && leaf.consequence) ? leaf.consequence : '';
  document.getElementById('wzBack').style.display = 'inline-block';
}
function wzBack(){
  if (!wzPath.length) return;
  wzPath.pop(); wzLeaf = '';
  // 简单回退：从 root 重放剩余路径
  wzNode = (WZ[0].root || (WZ[0].steps && WZ[0].steps[0] && WZ[0].steps[0].id) || '');
  for (var i=0;i<wzPath.length;i++){
    var n = WZ[0].nodes[wzNode];
    var opt = n && (n.options||[]).find(function(o){return o.id===wzPath[i];});
    wzNode = opt && opt.next ? opt.next : '';
  }
  renderWz();
}
renderWz();

// 长说明折叠
var moreBtn = document.getElementById('moreBtn');
if (moreBtn) moreBtn.addEventListener('click', function(){
  var p = document.getElementById('detailP');
  var clipped = p.classList.toggle('clip');
  moreBtn.textContent = clipped ? '展开全文' : '收起';
  reportHeight();
});

// 把"内容需要多高"报给宿主，让窗口按内容长高，尽量一屏放下
function reportHeight(){
  try {
    if (!window.gateway || !gateway.fitHeight) return;
    var foot = document.querySelector('.foot');
    var els = [document.getElementById('content'), document.getElementById('remark')];
    var bottom = 0;
    for (var i=0;i<els.length;i++){
      if (!els[i]) continue;
      var r = els[i].getBoundingClientRect();
      bottom = Math.max(bottom, r.bottom + window.scrollY);
    }
    // body 的 padding-bottom 已经预留了 footer 的位置；再加上自绘标题栏 44px
    // 只用内容底边算，别拿 scrollHeight：它永远 >= 当前视口高，会让窗口只涨不缩
    var need = bottom + 88 + 44 + 6;
    gateway.fitHeight(Math.ceil(need));
  } catch(e) {}
}
setTimeout(reportHeight, 80);
setTimeout(reportHeight, 420);           // 图片/字体落位后再报一次
window.addEventListener('load', reportHeight);
var rzT = null;
window.addEventListener('resize', function(){
  clearTimeout(rzT); rzT = setTimeout(reportHeight, 120);
});
setTimeout(function(){window.scrollTo(0,0);},0);
</script></body></html>
)HTML")
        .replace("__HEADLINE__", esc(headline))
        .replace("__DETAIL__", esc(detail))
        .replace("__SUBCLASS__", detail.size() > 160 ? " clip" : "")
        .replace("__MOREBTN__", detail.size() > 160
                     ? "<button class='more' id='moreBtn'>展开全文</button>" : "")
        .replace("__BLOCKS__", content)
        .replace("<!--STANCE-->", stanceHtml)
        .replace("__BRIEF__", briefHtml)
        .replace("__CONFLICT__", conflictHtml)
        .replace("__THEMEVARS__", themeVars(theme))
        .replace(
        "__THEMEPOLISH__",
        "button{transition:border-color .14s ease,background .14s ease,"
        "color .14s ease,box-shadow .14s ease,transform 120ms ease-out}"
        "button:active,button.primary:active,button.ghost:active{"
        "transform:scale(.97) translateY(.5px)}")
        .replace("__THEMEEXTRA__", themeExtra(theme))
        .replace("__LEVEL__", esc(ask.value("level").toString("L1")))
        .replace("__H1ATTR__", g_integrated ? QString(" style=\"display:none\"") : QString())
        .replace("__LEVELBADGE__", ask.value("level").toString() == "L3" ? "<span class='lv3'>L3 · 需按住确认</span>" : "")
        .replace("__EDITHIDDEN__", ask.value("editable").toBool() ? QString() : QStringLiteral(" class=\"hide\""))
        .replace("__DRAFT__", esc(ask.value("draft").toString()))
        .replace("__DEADLINEHTML__", deadlineHtml)
        .replace("__REMARK__", remarkHtml)
        // allow_unsure=false 时把"我不确定"收起来：这条问题就该给个明确答复，
        // 或者干脆设计成不需要猜。字段以前写在 schema 里但没人读。
        .replace("__UNSUREBTN__", ask.value("allow_unsure").toBool(true)
                     ? QString::fromUtf8("<button id=\"unsureBtn\" class=\"ghost\">我不确定，你去查</button>")
                     : QString())
        .replace("__MODE__", escAttr(ask.value("mode").toString()))
        .replace("__WIZARDS__", wizardData)
        .replace("__TBTOTAL__", QString::number(qMax(1, ask.value("timeout_s").toInt(90)) * 1000))
        .replace("__KEYVAL__", escAttr(ask.value("key").toString()))
        .replace("__REMEMBERABLE__",
                 (!ask.value("key").toString().isEmpty()
                  && ask.value("level").toString("L1") != "L3"
                  && ask.value("rememberable").toBool(true)) ? "true" : "false");
}

#include "bridge.h"
#include "bridge.moc"

class AskPage : public QWebEnginePage {
public:
    using QWebEnginePage::QWebEnginePage;
    // 提问窗只负责"把这个问题答完"。以前 markdown 里的链接是裸 <a href>，
    // 点一下整页就导航走，表单和已选内容全没，答案也交不出去。
    // 现在主框架不许导航：http/https/mailto 交给系统浏览器，其余一律不动。
    bool acceptNavigationRequest(const QUrl &url, NavigationType type, bool isMainFrame) override {
        Q_UNUSED(type);
        if (!isMainFrame) return true;        // 预览 iframe（srcdoc）不归这里管
        if (url.isEmpty()) return true;
        const QString s = url.scheme();
        if (s == "asklive" || s == "about" || s == "data" || s == "blob") return true;
        if (s == "http" || s == "https" || s == "mailto") QDesktopServices::openUrl(url);
        return false;
    }
    // 降级路径：桥不可用时仍用 title 回传
    void onTitle(const QString &t) {
        if (!t.startsWith("ASK:")) return;
        QJsonObject d = QJsonDocument::fromJson(QUrl::fromPercentEncoding(t.mid(4).toUtf8()).toUtf8()).object();
        d["ts"] = QString::number(QDateTime::currentSecsSinceEpoch());
        d["bridge"] = "title-fallback";
        QFile f(g_answerPath);
        f.open(QIODevice::WriteOnly);
        f.write(QJsonDocument(d).toJson(QJsonDocument::Indented));
        f.close();
        qInfo().noquote() << "ANSWER(fallback) " << QJsonDocument(d).toJson(QJsonDocument::Compact);
        QApplication::quit();
    }
};

// ---------- 窗口外观：条 + 配色 ----------
struct Pal { QString bg, line, fg, acc; };
static Pal barPal(const QString &t) {
    if (t == "doubao-light" || t.isEmpty()) return {"#FFFFFF", "#E6E8EE", "#1A1D24", "#3D6BFF"};
    if (t == "aurora") return {"#101a33", "rgba(122,162,255,.28)", "#e8eeff", "#7aa2ff"};
    if (t == "cyber")  return {"#0d0e16", "#2a2440", "#ece9ff", "#00e5ff"};
    if (t == "paper")  return {"#efe9dc", "#ddd6c8", "#221f1a", "#8a5a2b"};
    return {"#14171e", "#2b313c", "#e7eaf0", "#5b8cff"};
}

class TitleBar : public QWidget {
public:
    explicit TitleBar(const QString &title, const Pal &p, bool l3 = false, QWidget *parent = nullptr)
        : QWidget(parent), m_full(title) {
        setFixedHeight(44);
        setStyleSheet(QString("QWidget#bar{background:%1;border-bottom:1px solid %2}"
                              "QLabel#ttl{color:%3;font-size:13.5px;font-weight:600;letter-spacing:.3px}"
                              "QLabel#dot{color:%4;font-size:15px}"
                              "QToolButton{color:#8A90A0;border:0;background:transparent;font-size:13px;"
                              "border-radius:7px}"
                              "QToolButton:hover{background:#F1F3F7;color:%3}")
                          .arg(p.bg, p.line, p.fg, p.acc));
        setObjectName("bar");
        auto *lay = new QHBoxLayout(this);
        lay->setContentsMargins(28, 0, 20, 0);
        lay->setSpacing(8);
        auto *dot = new QLabel(QString::fromUtf8("\u25CF"), this);
        dot->setObjectName("dot");
        lay->addWidget(dot, 0);
        auto *t = new QLabel(this);
        t->setObjectName("ttl");
        t->setText(title);
        lay->addWidget(t, 1);
        if (l3) {
            auto *b = new QLabel(QString::fromUtf8("强制确认"), this);
            b->setStyleSheet("background:#FFF4E0;color:#9A5B00;border:1px solid #F7DEB4;border-radius:6px;"
                             "padding:2px 8px;font-size:11px;font-weight:600");
            lay->addWidget(b, 0);
        }
        auto *close = new QToolButton(this);
        close->setText(QString::fromUtf8("\u2715"));
        close->setFixedSize(28, 28);
        close->setCursor(Qt::PointingHandCursor);
        // 标题栏按钮绝不抢焦点：它拿到焦点后按空格就等于点"关闭"，
        // 用户只是想翻页/试听，窗口直接没了，而且不留任何答案。
        close->setFocusPolicy(Qt::NoFocus);
        QObject::connect(close, &QToolButton::clicked, [this] {
            if (auto *w = window()) w->close();
        });
        lay->addWidget(close, 0);
    }
protected:
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton) {
            if (auto *h = window()->windowHandle()) h->startSystemMove();
        }
    }
    void resizeEvent(QResizeEvent *) override {
        auto *lbl = findChild<QLabel *>("ttl");
        if (lbl) lbl->setText(lbl->fontMetrics().elidedText(m_full, Qt::ElideRight, width() - 70));
    }
private:
    QString m_full;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QElapsedTimer boot; boot.start();

    QStringList args = app.arguments();
    if (args.contains("--mock")) {
        const QString mp = args.value(args.indexOf("--mock") + 1);
        QWidget *mw = new QWidget;
        mw->setWindowTitle("chatwin-mock");
        mw->resize(900, 660);
        QWebEngineView *mv = new QWebEngineView(mw);
        mv->setGeometry(0, 0, 900, 660);
        mv->setUrl(QUrl::fromLocalFile(mp));
        mw->show();
        return app.exec();
    }
    if (args.size() < 3) { qCritical() << "用法: askwin ask.json answer.json [--timeout 90] [--selftest] [--shot out.png]"; return 2; }
    const QString askPath = args.at(1);
    g_answerPath = args.at(2);
    // 交互标记与权威状态都放在 job 的临时目录里，与 answer.json 同级
    g_engagedPath = QFileInfo(askPath).absolutePath() + QStringLiteral("/engaged");
    const bool selftest = args.contains("--selftest");
    const bool navtest = args.contains("--navtest");
    QString shot;
    for (int i = 2; i + 1 < args.size(); ++i) if (args[i] == "--shot") shot = args[i+1];
    int timeout = 90, shotDelay = 1000;
    for (int i = 2; i + 1 < args.size(); ++i) {
        if (args[i] == "--timeout") timeout = args[i+1].toInt();
        if (args[i] == "--shot-delay") shotDelay = args[i+1].toInt();
    }

    QFile f(askPath);
    if (!f.open(QIODevice::ReadOnly)) { qCritical() << "打不开请求文件"; return 2; }
    const QJsonObject ask = QJsonDocument::fromJson(f.readAll()).object();

    const QString theme = ask.value("theme").toString().isEmpty()
        ? cfgGet("theme", "doubao-light").toString() : ask.value("theme").toString();
    const QString decor = ask.value("decor").toString().isEmpty()
        ? cfgGet("decor", "integrated").toString() : ask.value("decor").toString();
    const bool integrated = decor != "native";
    g_integrated = integrated;
    g_theme = theme;

    QFile jsf(QCoreApplication::applicationDirPath() + "/qwebchannel.js");
    // 装到 /usr/bin 或 ~/.local/bin 后二进制旁边没有这个脚本，弹窗会退化成纯文本，
    // 因此补两条安装位置的回退，与 chatwin 的处理保持一致
    if (!jsf.exists()) jsf.setFileName(QStringLiteral("/usr/lib/ask-gateway/qwebchannel.js"));
    if (!jsf.exists()) jsf.setFileName(QDir::homePath() + QStringLiteral("/.local/share/ask-gateway/qwebchannel.js"));
    const QString channelJs = jsf.open(QIODevice::ReadOnly) ? QString::fromUtf8(jsf.readAll()) : QString();
    if (channelJs.isEmpty()) qWarning() << "缺 qwebchannel.js，将走 title 降级";

    QWidget win;
    win.setObjectName("root");
    win.setAttribute(Qt::WA_DeleteOnClose, false);
    auto *lay = new QVBoxLayout(&win);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);

    QWebEngineView view;
    AskPage *page = new AskPage(&view);
    view.setPage(page);
    QObject::connect(page, &QWebEnginePage::titleChanged, page, &AskPage::onTitle);

    Bridge bridge;
    QWebChannel channel(&view);
    channel.registerObject("gateway", &bridge);
    int fitBudget = 10;   // 只在前几次上报时自动调高，之后尊重用户手动拖拽
    bridge.onFitHeight = [&win, &fitBudget](int need) {
        if (g_selftest) return;
        if (qgetenv("ASK_AUTOFIT") == "0") return;   // 关掉自适应，固定尺寸
        if (fitBudget-- <= 0) return;
        const QScreen *sc = win.screen() ? win.screen() : QGuiApplication::primaryScreen();
        if (!sc) return;
        const int maxH = int(sc->availableGeometry().height() * 0.84);
        const int h = qBound(320, need, maxH);
        if (qAbs(h - win.height()) > 8) win.resize(win.width(), h);
    };
    page->setWebChannel(&channel);

    const QString headline = ask.value("headline").toString();
    const QString level = ask.value("level").toString("L1");
    {
        int grace = ask.value("revoke_ms").toInt(-1);
        if (grace < 0) grace = qEnvironmentVariableIntValue("ASK_REVOKE_MS");
        if (grace <= 0 && qEnvironmentVariableIsEmpty("ASK_REVOKE_MS")) grace = 5000;  // 6 秒级反悔窗才好按
        if (level == "L3") grace = 0;   // 强制确认不提供反悔，避免误触后又被撤销
        bridge.setGraceMs(grace);
    }
    if (integrated) {
        win.setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
        lay->addWidget(new TitleBar(headline, barPal(theme), level == "L3", &win), 0);
    }
    lay->addWidget(&view, 1);
    win.setWindowTitle(headline);
    {
        QPixmap ip;
        ip.loadFromData(QByteArray::fromBase64(QByteArray(ASK_ICON_B64)), "PNG");
        if (!ip.isNull()) win.setWindowIcon(QIcon(ip));
    }

    if (!selftest && (level == "L2" || level == "L3")) win.setWindowFlag(Qt::WindowStaysOnTopHint, true);
    g_selftest = selftest;
    if (selftest) { win.setAttribute(Qt::WA_DontShowOnScreen, true); view.setAttribute(Qt::WA_DontShowOnScreen, true); }
    qInfo() << "QApplication ready:" << boot.elapsed() << "ms";

    QObject::connect(&view, &QWebEngineView::loadFinished, [&, shot](bool ok) {
        qInfo() << "page loaded:" << boot.elapsed() << "ms ok=" << ok;

        if (!channelJs.isEmpty()) {
            page->runJavaScript(channelJs);
            page->runJavaScript(
                "new QWebChannel(qt.webChannelTransport, function(ch){"
                "  window.gateway = ch.objects.gateway; window.__ready = true;"
                "  window.scrollTo(0,0);"
                "});");
        }

        // 调试探针：ASK_PROBE_JS="<js 表达式>" 在 ASK_PROBE_DELAY_MS（默认 1500）后执行并打日志
        if (!qEnvironmentVariable("ASK_PROBE_JS").isEmpty()) {
            const QString js = qEnvironmentVariable("ASK_PROBE_JS");
            const int delay = qEnvironmentVariableIntValue("ASK_PROBE_DELAY_MS") ? qEnvironmentVariableIntValue("ASK_PROBE_DELAY_MS") : 1500;
            QTimer::singleShot(delay, [page, js] {
                page->runJavaScript(js, [](const QVariant &v) { qInfo().noquote() << "PROBE " << v.toString(); });
            });
        }

        if (qgetenv("ASK_DEBUG_JS") == "1") {
            QTimer::singleShot(900, [page] {
                page->runJavaScript("JSON.stringify({y:scrollY,h:document.body.scrollHeight,t:document.body.innerText.slice(0,60),w:innerWidth,hh:innerHeight})",
                    [](const QVariant &v){ qInfo().noquote() << "JS " << v.toString(); });
            });
        }
        if (!shot.isEmpty()) {
            QTimer::singleShot(qEnvironmentVariableIntValue("ASK_SHOT_DELAY_MS") ? qEnvironmentVariableIntValue("ASK_SHOT_DELAY_MS") : shotDelay, [&view, &win, shot] {
                (win.isVisible() ? win.grab() : view.grab()).save(shot);
                qInfo() << "screenshot saved:" << shot;
                if (qgetenv("ASK_SHOT_ONLY") == "1") QApplication::quit();
            });
        }

        if (selftest) {
            auto *poll = new QTimer(&view);
            poll->setInterval(150);
            QObject::connect(poll, &QTimer::timeout, [&, poll] {
                page->runJavaScript("window.__ready===true || window.gateway!==undefined",
                    [&, poll](const QVariant &v) {
                        if (!v.toBool()) return;
                        page->runJavaScript(R"JS(
                          (function step(n){
                            var wz = document.querySelector('[data-wz]');
                            if (wz && n > 0) { wz.click(); setTimeout(function(){ step(n-1); }, 250); return; }
                            var c = document.querySelector('[data-choice]');
                            if (c) { pick(c, c.dataset.choice); submit('click'); return; }
                            var m = document.querySelector('.multi input');
                            if (m) { m.checked = true; submit('click'); return; }
                            var ub = document.getElementById('unsureBtn');
                            if (ub) { ub.click(); return; }
                            submit('click');
                          })(3); 'x';
                        )JS",
                            [](const QVariant &) { qInfo() << "selftest clicked"; });
                        poll->stop();
                    });
            });
            poll->start();
            QTimer::singleShot(5000, [] { qInfo() << "selftest timeout"; QApplication::quit(); });
        }
    });

    // 位置：记住上次，但校验它仍落在某块屏幕里；否则居中
    bool applying = false;
    const QJsonObject pos = cfgGet("position").toObject();
    const QScreen *psc = QGuiApplication::primaryScreen();
    const QRect avail = psc ? psc->availableGeometry() : QRect(0, 0, 1920, 1080);
    int defW = qBound(820, int(avail.width() * 0.46), 1120);
    int defH = qBound(420, int(avail.height() * 0.62), int(avail.height() * 0.86));
    if (pos.contains("w")) defW = qBound(680, pos.value("w").toInt(), avail.width() - 40);
    if (pos.contains("h")) defH = qBound(320, pos.value("h").toInt(), int(avail.height() * 0.84));
    win.resize(defW, defH);

    if (!selftest && cfgGet("remember_position", true).toBool() && pos.contains("x") && pos.contains("y")) {
        const QRect want(pos.value("x").toInt(), pos.value("y").toInt(), defW, defH);
        bool ok = false;
        for (const QScreen *sc : QGuiApplication::screens()) {
            const QRect g = sc->availableGeometry();
            const QRect inter = g.intersected(want);
            if (inter.width() * inter.height() >= 0.3 * want.width() * want.height()) { ok = true; break; }
        }
        if (ok) { applying = true; win.move(want.topLeft()); win.resize(want.size()); }
    }
    if (!pos.contains("x") || applying == false) {
        if (const QScreen *sc = QGuiApplication::primaryScreen()) {
            const QRect g = sc->availableGeometry();
            win.move(g.center() - QPoint(defW / 2, defH / 2));
        }
    }
    applying = false;

    // 调试用：ASK_SIZE="760x1400" 直接开一个高窗，方便一次看完整页
    if (!qEnvironmentVariable("ASK_SIZE").isEmpty()) {
        const QStringList wh = qEnvironmentVariable("ASK_SIZE").split('x');
        if (wh.size() == 2) win.resize(wh[0].toInt(), wh[1].toInt());
    }

    QTimer posTimer;
    posTimer.setSingleShot(true);
    posTimer.setInterval(600);
    QObject::connect(&posTimer, &QTimer::timeout, [&win, selftest] {
        if (selftest) return;
        cfgSet("position", QJsonObject{{"x", win.x()}, {"y", win.y()},
                                       {"w", win.width()}, {"h", win.height()}});
    });
    struct MoveWatch : QObject {
        QTimer *t = nullptr;
        bool eventFilter(QObject *, QEvent *e) override {
            if (e->type() == QEvent::Move || e->type() == QEvent::Resize) t->start();
            return false;
        }
    };
    static MoveWatch mw;
    mw.t = &posTimer;
    win.installEventFilter(&mw);

    const QString html = buildHtml(ask);
    if (qEnvironmentVariableIsSet("ASK_DUMP_HTML")) {   // 排查渲染问题用
        QFile f(qEnvironmentVariable("ASK_DUMP_HTML"));
        if (f.open(QIODevice::WriteOnly)) f.write(html.toUtf8());
    }
    if (!qEnvironmentVariable("ASK_DUMP_HTML").isEmpty()) {
        QFile df(qEnvironmentVariable("ASK_DUMP_HTML")); df.open(QIODevice::WriteOnly);
        df.write(html.toUtf8()); df.close();
    }
    view.setHtml(html, QUrl("asklive://local/"));

    // 顶部时间条：只读守护进程写的权威状态（它只在跃迁时写，不是逐帧），
    // 两次采样之间由页面自己插值，所以条是连续走的，不会一格一格跳。
    {
        const QString statePath = QFileInfo(askPath).absolutePath() + QStringLiteral("/state.json");
        const int totalFallback = qMax(1, timeout) * 1000;
        auto *barTimer = new QTimer(&win);
        barTimer->setInterval(500);
        QObject::connect(barTimer, &QTimer::timeout, &view, [&view, statePath, totalFallback] {
            int total = totalFallback, remain = totalFallback;
            bool paused = false;
            QFile sf(statePath);
            if (sf.open(QIODevice::ReadOnly)) {
                const QJsonObject st = QJsonDocument::fromJson(sf.readAll()).object();
                sf.close();
                if (st.value("total_ms").toDouble(0) > 0) total = int(st.value("total_ms").toDouble());
                const double rem0 = st.value("remain_ms").toDouble(double(total));
                const double ts = st.value("ts_ms").toDouble(0);
                paused = st.value("paused").toBool(false);
                const double now = double(QDateTime::currentMSecsSinceEpoch());
                remain = int(paused ? rem0 : qMax(0.0, rem0 - (now - ts)));
                if (st.value("done").toBool(false)) remain = 0;
            }
            view.page()->runJavaScript(QStringLiteral("setTimeBar(%1,%2,%3)")
                .arg(remain).arg(total).arg(paused ? QStringLiteral("true") : QStringLiteral("false")));
        });
        barTimer->start();
    }

    // 回归用：--navtest 自动点一下正文里第一个外链，然后看窗口有没有被导航走。
    // 页面地址还是 asklive:// 就说明外链被拦下（交给系统浏览器）了。
    if (navtest) {
        QTimer::singleShot(1500, [&view] {
            view.page()->runJavaScript(
                "var a=document.querySelector('#content a[href^=\"http\"]');"
                "if(a){a.click(); a.href;} else 'NO_LINK';",
                [](const QVariant &v) { qInfo() << "NAVTEST clicked" << v.toString(); });
        });
        QTimer::singleShot(3200, [&view] {
            const QString u = view.url().toString();
            qInfo().noquote() << "NAVTEST url" << u;
            QApplication::exit(u.startsWith("http") ? 9 : 0);
        });
    }

    if (!selftest) {
        // L0 = 安静出现：不抢焦点、不置顶，也不把光标从你正在打字的窗口里拿走。
        // 以前 L0 和 L1 走的是同一条路，档位写了等于没写。
        if (level == "L0") win.setAttribute(Qt::WA_ShowWithoutActivating, true);
        win.show();
        if (level != "L0") view.setFocus();   // 键盘归页面，别让标题栏按钮吃掉空格/回车
        if (level == "L2" || level == "L3") { win.raise(); win.activateWindow(); }
    }
    // 这条只防"守护崩了留下一个孤儿窗口"：正常收窗由守护负责（到点，或调用方先断）。
    // 所以给到守护到期之后再留 30 分钟余量，冻结/恢复期间不会被它杀掉。
    QTimer::singleShot((timeout + 3 + 1800) * 1000, [] { qInfo() << "watchdog timeout"; QApplication::quit(); });
    const int rc = app.exec();
    qInfo() << "exit after:" << boot.elapsed() << "ms";
    if (navtest) return rc;      // 这条只验证"页面有没有被外链带走"，不产出答案
    if (!QFile::exists(g_answerPath)) return 3;
    return rc;
}
