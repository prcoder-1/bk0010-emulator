#include "McpServer.h"
#include "../ui/QtFormat.h"
#include "Disasm.h"
#include "Instr.h"
#include "Screen.h"
#include "BkKeys.h"
#include "Typist.h"
#include "ScreenOcr.h"
#include <QJsonDocument>
#include <QFile>
#include <QStringList>
#include <QImage>
#include <QBuffer>
#include <QElapsedTimer>
#include <QStandardPaths>
#include "../ui/AzPaths.h"
#include <tuple>
#include <iostream>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>

using bk::Board;

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

// Читаемая подпись кода КОИ-7: " <enter>", " 'A'", " 'Ю'" — или пусто.
static QString keyLabel(uint16_t code) {
    if (const char* n = bk::bkKeyName(code)) return QString(" <%1>").arg(n);
    if (code >= 0x20 && code < 0x7F) return QString(" '%1'").arg(QChar(code));
    if (code >= 0140 && code <= 0177) {
        const QString h1 = QString::fromUtf8(bk::kKoi7H1Utf8);
        const int idx = code - 0140;
        if (idx < h1.size()) return QString(" '%1'").arg(h1.at(idx));
    }
    return QString();
}

// WAV-образ в памяти: PCM 16 бит стерео, s — кадры L, R вперемешку.
static void writeWavBytes(QByteArray& out, const std::vector<int16_t>& s, int rate) {
    out.clear();
    auto u32 = [&](uint32_t v) { char b[4] = {char(v), char(v >> 8), char(v >> 16), char(v >> 24)}; out.append(b, 4); };
    auto u16 = [&](uint16_t v) { char b[2] = {char(v), char(v >> 8)}; out.append(b, 2); };
    const uint32_t dataBytes = (uint32_t)s.size() * 2;
    out.append("RIFF", 4); u32(36 + dataBytes); out.append("WAVE", 4);
    out.append("fmt ", 4); u32(16); u16(1); u16(2);       // PCM, 2 channels
    u32(rate); u32(rate * 4); u16(4); u16(16);            // byte rate, block align, bits
    out.append("data", 4); u32(dataBytes);
    if (dataBytes) out.append(reinterpret_cast<const char*>(s.data()), dataBytes);
}

// Write stereo 16-bit PCM frames as a WAV file.
static bool writeWav(const QString& path, const std::vector<int16_t>& s, int rate) {
    QByteArray wav;
    writeWavBytes(wav, s, rate);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const bool ok = f.write(wav) == wav.size();
    f.close();
    return ok;
}

static QJsonObject textContent(const QString& text, bool isError = false);
static QJsonObject fail(const QString& m) { return textContent("Error: " + m, true); }

static QJsonObject textContent(const QString& text, bool isError) {
    QJsonObject c; c["type"] = "text"; c["text"] = text;
    QJsonArray arr; arr.append(c);
    QJsonObject r; r["content"] = arr; r["isError"] = isError;
    return r;
}

// Parse a number given as JSON int or a string in C-style/octal/hex/decimal.
static bool parseNumber(const QJsonValue& v, long& out) {
    if (v.isDouble()) { out = (long)v.toDouble(); return true; }
    if (v.isString()) {
        QString s = v.toString().trimmed();
        bool ok = false;
        if (s.startsWith("0x") || s.startsWith("0X")) out = s.mid(2).toLong(&ok, 16);
        else if (s.startsWith("0o")) out = s.mid(2).toLong(&ok, 8);
        else if (s.startsWith("0") && s.size() > 1) out = s.toLong(&ok, 8); // leading 0 => octal (BK convention)
        else out = s.toLong(&ok, 10);
        return ok;
    }
    return false;
}

McpServer::McpServer(std::string romDir, const bk::Board::Setup& setup, const bk::Board::Media& media,
                     bk::MachineChoice choice)
    : romDir_(std::move(romDir)), choice_(choice), azCfg_(setup.azCfg) {
    romsOk_ = board_.powerOn(setup, romDir_);
    board_.kngmd().fdd().setLog(true);    // сервер — инструмент отладки: журнал НГМД сразу
    std::string err;
    if (!media.empty() && (!board_.bootMedia(media, err) || !err.empty()))
        std::cerr << "mcp: " << err << "\n";
    board_.trace().setEnabled(true);      // collect hot-spot data from the start
    board_.trace().setFlameEnabled(true); // maintain the shadow call stack (bk_backtrace)
    board_.setSpeakerLog(true);           // фронты динамика — для разбора звука в bk_audio
    // Описания инструментов (toolDefs) и обработчики (BK_MCP_TOOLS) живут в разных местах —
    // расхождение видно сразу при запуске.
    QStringList declared;
#define BK_MCP_NAME(n) declared << #n;
    BK_MCP_TOOLS(BK_MCP_NAME)
#undef BK_MCP_NAME
    QStringList described;
    for (const QJsonValue& t : toolDefs()) described << t.toObject().value("name").toString();
    for (const QString& n : described)
        if (!declared.contains(n)) std::cerr << "mcp: у инструмента " << n.toStdString() << " нет обработчика\n";
    for (const QString& n : declared)
        if (!described.contains(n)) std::cerr << "mcp: у обработчика " << n.toStdString() << " нет описания\n";
}

bool McpServer::switchMachine(bk::Machine m) {
    if (m == board_.machine()) return false;
    const bool want11 = m == bk::Machine::Bk0011m;
    board_.setMachine(m);
    board_.setScanlineRender(want11);    // палитры 11М меняются по ходу кадра
    // БК-0010 1985 года — без платы СМК-512: та закрыла бы Фокал (smk в bk_reset ставит её).
    if (m == bk::Machine::Bk0010Focal) board_.setSmk512(false);
    romsOk_ = board_.loadRoms(romDir_);
    board_.reset();
    cyrState_ = false;
    lastBin_.clear();                    // питание выключали — программы в памяти нет
    return true;
}

// Под AZБК протокол AY и опрос порта отсчёты не глушат: ЦАП платы держит последний.
static const char* covoxModeName(bk::Board::CovoxMode m, bool az) {
    switch (m) {
    case bk::Board::CovoxMode::Off:     return "выкл";
    case bk::Board::CovoxMode::Idle:    return "записей не было";
    case bk::Board::CovoxMode::AyMuted:
        return az ? "держит отсчёт — в порт идёт протокол AY" : "молчит — в порт идёт протокол AY";
    case bk::Board::CovoxMode::PortInput:
        return az ? "держит отсчёт — порт опрашивают (джойстик, мышь)" : "молчит — порт опрашивают (джойстик, мышь)";
    case bk::Board::CovoxMode::Active:  return "звучит";
    }
    return "";
}

// «Менестрель»: по каждому таймеру режим и код счётчиков (код = 1000000 / частота).
QString McpServer::menestrelState() const {
    const bk::Menestrel& m = board_.menestrelDev();
    QString s = QString("\n  Менестрель режим «%1»").arg(m.five() ? 5 : 6);
    for (int t = 0; t < 2; ++t) {
        const bk::Pit8253& p = m.pit(t);
        s += QString("\n    %1 (GATE %2):").arg(t ? "правый" : "левый ").arg(p.gate() ? 1 : 0);
        for (int c = 0; c < 3; ++c)
            s += p.running(c) ? QString("  сч%1 реж%2 код %3 (%4 Гц)").arg(c).arg(p.mode(c)).arg(oct6(p.reload(c)))
                                    .arg(1000000.0 / (p.reload(c) ? p.reload(c) : 65536), 0, 'f', 1)
                              : QString("  сч%1 —").arg(c);
    }
    return s;
}

QString McpServer::machineText() {
    const bool b11 = board_.bk11();
    QString s = QString("Машина: %1 (выбор: %10), ЦП %2 МГц, кадр %3 тактов (%4 Гц). AY-3-8910 %5, "
                        "СМК-512 %6, отрисовка %7. Второй AY (2AY) %8, Covox %9.")
        .arg(QString::fromUtf8(bk::Board::machineName(board_.machine())))
        .arg(board_.cpuFreqHz() / 1000000).arg(board_.ticksPerFrame())
        .arg(board_.frameRateHz(), 0, 'f', 2)
        .arg(board_.ay() ? "вкл" : "выкл").arg(board_.smk512() ? "вкл" : "выкл")
        .arg(board_.scanlineRender() ? "по лучу" : "покадровая")
        .arg(board_.ay2() ? "вкл" : "выкл").arg(board_.covox() ? "вкл" : "выкл")
        .arg(choice_ == bk::MachineChoice::Auto ? QString("auto — по программе")
                                                : QString::fromLatin1(bk::Board::machineChoiceName(choice_)));
    if (board_.menestrel())
        s += QString(" «Менестрель» вкл, режим «%1»%2.").arg(board_.menestrelFive() ? 5 : 6)
                 .arg(board_.memory().peekWord(0140000) == 0104014 ? ", ПЗУ БММ в 0140000" : "");
    if (board_.diskAttached(0)) s += QString(" Дискета A: %1.").arg(QString::fromStdString(board_.diskPath(0)));
    for (int u = 0; u < bk::Ide::DRIVES; ++u)
        if (board_.hddAttached(u))
            s += QString(" Винчестер %1 (%2): %3.").arg(u ? "slave" : "master")
                     .arg(board_.hddSamara() ? "«Самара»" : "СМК-512")
                     .arg(QString::fromStdString(board_.ide().drive(u).path()));
    if (!romsOk_) s += QString(" ⚠ ПЗУ %1 не загружены из %2.").arg(b11 ? "БК-0011М" : "БК-0010")
                           .arg(QString::fromStdString(romDir_));
    if (board_.azbk()) {
        s += QString(" Контроллер AZБК: карта SD %1%2%3, экран %4.")
                 .arg(QString::fromStdString(board_.az().config().sdDir))
                 .arg(board_.az().config().mod037 ? ", доработка 037" : "")
                 .arg(b11 && board_.az().config().noMon ? ", доработка монитора (БОС даёт плата)" : "")
                 .arg(board_.azVga() ? "VGA платы" : "ТВ БК");
        for (const auto& u : board_.az().ctrl().units())
            s += QString(" AZ%1: %2 (%3 блоков).").arg(u.unit).arg(QString::fromStdString(u.host.empty() ? u.name : u.host)).arg(u.blocks);
    }
    return s;
}

// Сводка по контроллеру НГМД для bk_io_state. Длины последних полей — главное:
// поле идентификатора это 5 слов, поле данных 258; всё, что короче, означает, что
// процессор не поспел за темпом обмена и передача оборвалась.
QString McpServer::fddLog(int limit) const {
    const bk::Fdd& f = board_.kngmd().fdd();
    const auto& lg = f.log();
    QString out = QString("\nЖурнал НГМД (последние %1 из %2):").arg(limit).arg(lg.size());
    const int n = static_cast<int>(lg.size());
    const int start = static_cast<int>(f.logStart());
    const int show = std::min(limit, n);
    for (int j = n - show; j < n; ++j) {
        const auto& e = lg[(start + j) % n];
        const char* k = e.kind == bk::Fdd::LogEntry::Kind::Cmd    ? "КОМАНДА"
                      : e.kind == bk::Fdd::LogEntry::Kind::Marker ? "МАРКЕР "
                      : e.kind == bk::Fdd::LogEntry::Kind::Data   ? "слово  "
                      : e.kind == bk::Fdd::LogEntry::Kind::Write  ? "ЗАПИСЬ "
                      : e.kind == bk::Fdd::LogEntry::Kind::Lost   ? "ПОТЕРЯ " : "сост.  ";
        out += QString("\n  %1 %2  дор %3 ст %4 гол %5  из %6")
                   .arg(k).arg(oct6(e.value)).arg(e.track).arg(e.side).arg(e.head).arg(oct6(e.pc));
    }
    return out;
}

// Регистры НЖМД — в логике ATA (как их видит накопитель); процессор читает их
// проинвертированными (оба контроллера ставят инвертирующие буферы).
// Логические диски винчестера по его разметке (блок 7 «АльтПро» или блок 1 «Самары»).
static QString hddMapText(const bk::HddMap& m) {
    if (m.kind == bk::HddMap::Kind::None) return "\n            разметка не опознана (ни «АльтПро», ни «Самара»)";
    QString out = QString("\n            разметка «%1», логических дисков: %2, автозагрузка %3")
        .arg(QString::fromUtf8(bk::hddMapName(m.kind))).arg(m.disks.size())
        .arg(m.bootUnit >= 2 && m.bootUnit < 2 + 24 ? QString("%1:").arg(QChar('A' + m.bootUnit)) : QString("—"));
    for (const auto& ld : m.disks) {
        QString fl;
        if (ld.flags & 010) fl += ", защита от записи";
        if (ld.flags & 020) fl += ", защита от чтения";
        out += QString("\n              %1: блоки %2–%3 (%4)%5")
            .arg(ld.unit < 26 ? QString(QChar('A' + ld.unit)) : QString::number(ld.unit))
            .arg(ld.first).arg(ld.first + ld.blocks - 1).arg(ld.blocks).arg(fl);
    }
    return out;
}

QString McpServer::hddState() const {
    QString out = QString("\n  НЖМД      контроллер %1%2")
        .arg(board_.hddSamara() ? "«Самара», регистры 0177620/0177622, 0177640–0177656"
                                : "СМК-512, регистры 0177740–0177757")
        .arg(board_.hddOnBus() ? "" : " — НЕ на шине (нет платы или контроллера)");
    for (int u = 0; u < bk::Ide::DRIVES; ++u) {
        const bk::HddDrive& d = board_.ide().drive(u);
        if (!d.attached()) continue;
        using R = bk::HddDrive;
        const uint16_t st = d.peek(R::STATUS_CMD);
        out += QString("\n  НЖМД %1 %2 «%3», C/H/S %4/%5/%6 (%7 Мбайт)%8"
                       "\n            статус %9 [%10%11%12%13%14], ошибка %15, счётчик %16, сектор %17, "
                       "цилиндр %18, головка %19; последняя команда %20, LBA %21")
            .arg(u ? "slave " : "master").arg(QString::fromStdString(d.path()))
            .arg(QString::fromStdString(d.model()))
            .arg(d.cylinders()).arg(d.heads()).arg(d.sectors()).arg(d.totalSectors() / 2048)
            .arg(d.readOnly() ? QString(", только чтение, записано в память секторов: %1").arg(d.dirtySectors())
                              : QString(", запись в файл"))
            .arg(QString("%1").arg(st, 2, 16, QChar('0')))
            .arg((st & R::ST_BSY) ? "BSY " : "").arg((st & R::ST_DRDY) ? "DRDY " : "")
            .arg((st & R::ST_DRQ) ? "DRQ " : "").arg((st & R::ST_DSC) ? "DSC " : "")
            .arg((st & R::ST_ERR) ? "ERR" : "")
            .arg(d.peek(R::ERR_FEAT), 2, 16, QChar('0'))
            .arg(d.peek(R::COUNT)).arg(d.peek(R::SECTOR))
            .arg((d.peek(R::CYL_HI) << 8) | d.peek(R::CYL_LO)).arg(d.peek(R::HEAD) & 017)
            .arg(QString("%1").arg(d.lastCommand(), 2, 16, QChar('0'))).arg(d.lastLba());
        out += hddMapText(bk::readHddMap(d));
    }
    return out;
}

QString McpServer::fddState() const {
    const bk::Fdd& f = board_.kngmd().fdd();
    const bk::Fdd::Stats& st = f.stats();
    QString disks;
    for (int d = 0; d < bk::Fdd::DRIVES; ++d)
        if (f.attached(d))
            disks += QString("\n    привод %1: %2%3").arg(d)
                         .arg(QString::fromStdString(f.path(d)))
                         .arg(f.readOnly(d) ? " (только чтение)" : "");
    QString lens;
    for (int i = 0; i < 8; ++i) {
        const int v = st.lastLen[(st.lastIdx + i) & 7];
        if (v) lens += QString(" %1").arg(v);
    }
    const uint16_t sv = f.statusView();
    return QString("\n  НГМД      привод %1, дорожка %2, сторона %3, сектор под головкой %4"
                   "\n            состояние %5 [%6%7%8%9], последняя команда %10"
                   "\n            слов %11, полей %12 (оборвано данных: %13), маркеров %14, шагов %15"
                   "\n            длины последних полей:%16%17"
                   "\n            запись: слов %18, опустошений %19, потерь %20; вызовов записи %21, сброшено чтением регистра %22")
        .arg(f.drive()).arg(f.track()).arg(f.side()).arg(f.sectorUnderHead())
        .arg(oct6(sv))
        .arg((sv & bk::Fdd::ST_TR)     ? "TR "   : "")
        .arg((sv & bk::Fdd::ST_INDEX)  ? "инд "  : "")
        .arg((sv & bk::Fdd::ST_CRCOK)  ? "CRC "  : "")
        .arg((sv & bk::Fdd::ST_TRACK0) ? "дор0"  : "")
        .arg(oct6(st.lastCmd))
        .arg(st.words).arg(st.fields).arg(st.shortData).arg(st.markers).arg(st.steps)
        .arg(lens.isEmpty() ? QString(" —") : lens)
        .arg(disks)
        .arg(st.written).arg(st.underruns).arg(st.lost).arg(st.wcalls).arg(st.wdropped);
}

// ---------------------------------------------------------------------------
// JSON-RPC transport (newline-delimited over stdio)
// ---------------------------------------------------------------------------
void McpServer::send(const QJsonObject& msg) const {
    QByteArray line = QJsonDocument(msg).toJson(QJsonDocument::Compact);
    std::cout.write(line.constData(), line.size());
    std::cout.put('\n');
    std::cout.flush();
}

void McpServer::reply(const QJsonValue& id, const QJsonObject& result) {
    QJsonObject o; o["jsonrpc"] = "2.0"; o["id"] = id; o["result"] = result;
    send(o);
}

void McpServer::replyError(const QJsonValue& id, int code, const QString& message) {
    QJsonObject err; err["code"] = code; err["message"] = message;
    QJsonObject o; o["jsonrpc"] = "2.0"; o["id"] = id; o["error"] = err;
    send(o);
}

int McpServer::run() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        QJsonParseError perr{};
        QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(line), &perr);
        if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
            std::cerr << "mcp: bad JSON: " << perr.errorString().toStdString() << "\n";
            continue;
        }
        handleMessage(doc.object());
    }
    return 0;
}

void McpServer::handleMessage(const QJsonObject& req) {
    const QString method = req.value("method").toString();
    const QJsonValue id = req.value("id");
    const bool isNotification = !req.contains("id");

    if (method == "initialize") {
        QJsonObject caps; caps["tools"] = QJsonObject{{"listChanged", false}};
        QJsonObject info; info["name"] = "bk0010-emulator"; info["version"] = "0.1";
        QString ver = req.value("params").toObject().value("protocolVersion").toString();
        if (ver.isEmpty()) ver = "2024-11-05";
        protoVer_ = ver;   // блок content type:"audio" появился в 2025-03-26
        QJsonObject res;
        res["protocolVersion"] = ver;
        res["capabilities"] = caps;
        res["serverInfo"] = info;
        reply(id, res);
        return;
    }
    if (method == "notifications/initialized" || isNotification) return; // no response
    if (method == "ping") { reply(id, QJsonObject{}); return; }
    if (method == "tools/list") {
        QJsonObject res; res["tools"] = toolDefs();
        reply(id, res);
        return;
    }
    if (method == "resources/list") { reply(id, QJsonObject{{"resources", QJsonArray{}}}); return; }
    if (method == "prompts/list")   { reply(id, QJsonObject{{"prompts", QJsonArray{}}}); return; }
    if (method == "tools/call") {
        const QJsonObject params = req.value("params").toObject();
        const QString name = params.value("name").toString();
        const QJsonObject args = params.value("arguments").toObject();
        QJsonObject result = callTool(name, args);
        reply(id, result);
        return;
    }
    replyError(id, -32601, "Method not found: " + method);
}

// ---------------------------------------------------------------------------
// tool definitions (name, description, JSON-Schema of arguments)
// ---------------------------------------------------------------------------
static QJsonObject schema(std::initializer_list<std::pair<QString, QJsonObject>> props,
                          std::initializer_list<QString> required = {}) {
    QJsonObject p;
    for (auto& kv : props) p[kv.first] = kv.second;
    QJsonArray req; for (auto& r : required) req.append(r);
    QJsonObject s; s["type"] = "object"; s["properties"] = p; s["required"] = req;
    return s;
}
static QJsonObject P(const QString& type, const QString& desc) {
    return QJsonObject{{"type", type}, {"description", desc}};
}
static QJsonObject tool(const QString& name, const QString& desc, const QJsonObject& sch) {
    return QJsonObject{{"name", name}, {"description", desc}, {"inputSchema", sch}};
}

QJsonArray McpServer::toolDefs() const {
    QJsonArray t;
    const QJsonObject addrArg = P("string", "Address (decimal, 0x hex, or leading-0 octal) OR a symbol name");

    t.append(tool("bk_load", "Load a .BIN game/program (boots the monitor first) and start it. "
                  "A .wav cassette works too: its program (the Maxim turbo body, else the first file with a "
                  "good checksum; x.wav#N = file N) is decoded and loaded at once, and the cassette stays in "
                  "the tape recorder past that file, so the program can read its next files from it (bk_tape). "
                  "Use frames to run it right away, and reset=true when loading a second game "
                  "so its trace/hotspot data is not mixed with the previous one. In the \"auto\" machine mode "
                  "(the default; see bk_machine) the program picks the machine: one that writes the 0177662 "
                  "register (БК-0011М palette/screen) or calls BOS runs on bk11m, anything else on bk10. "
                  "An explicit mode (bk10/bk11m, or `machine` here) keeps that machine and does not "
                  "check the program. On bk11m the load "
                  "goes like the BOS monitor's L / R6/1000 / G: power-on with a key held (BOS drops into "
                  "its monitor), the file into the user memory map, SP=01000, PSW from the monitor. "
                  "With the AZБК board on, the file goes into the RUNNING system (boot a DOS from AZ0 "
                  "first), as a DOS would load it: no reset, no machine switch, through the mapper windows.",
        schema({{"path", P("string", "Path to the .BIN file (or a .wav cassette, x.wav#N)")},
                {"machine", P("string", "\"auto\", \"bk10\", \"bk10f\" or \"bk11m\" for this load (default: the server's machine mode)")},
                {"run", P("boolean", "Set PC to the entry point and start (default true)")},
                {"reset", P("boolean", "Power-on reset + re-boot the monitor first (default false)")},
                {"frames", P("integer", "Run this many frames after loading (default 0)")}}, {"path"})));
    t.append(tool("bk_fdd_wlog", "Dump the floppy write log (every word the controller put on the disk: "
                  "M/W marker flag, value, track, side, head byte position, CPU PC) to a text file.",
        schema({{"path", P("string", "Output text file")},
                {"clear", P("boolean", "Clear the log after dumping")}})));
    t.append(tool("bk_disk_save", "Write the floppy image as it is in memory (with everything the BK wrote to "
                  "it) to a file. Writes by the BK change only the in-memory copy; this persists them. "
                  "`path` defaults to the image's own file.",
        schema({{"path", P("string", "Output image path (default: the attached file itself)")},
                {"drive", P("integer", "Drive 0..3 (default 0)")}})));
    t.append(tool("bk_reset", "Power-on reset the machine. `machine` switches the emulated model: "
                  "\"bk10\" (БК-0010-01, 3 MHz, BASIC ROM), \"bk10f\" (БК-0010 of 1985: FOCAL and the МСТД test ROM "
                  "instead of BASIC, membrane keyboard; boots into FOCAL; the СМК-512 is taken out unless `smk`) "
                  "or \"bk11m\" (БК-0011М, 4 MHz, 128 KB paged RAM, 16 palettes, "
                  "BOS ROM; floppy boot is done by BOS itself). `ay` turns the AY-3-8910 sound chip on 0177714 "
                  "on/off (default: on for bk11m, off for bk10). `cpu_phase` (0/1) picks the CPU-clock phase "
                  "relative to the 037 DRAM window that a real BK draws at random on power-up: 0 (default) "
                  "gives MOV (R0),R1 = 28 ticks, 1 gives 24. `smk` installs/removes the СМК-512 board "
                  "(its 512 KB are cleared, as at power-on). `disk` inserts a floppy image (re-read from the "
                  "host file, so a rebuilt image is picked up) and boots from it; an empty string ejects it. "
                  "`hdd` attaches a hard-disk image in GID's HDI format (512-byte ATA IDENTIFY header + raw "
                  "sectors) as the IDE master and boots from it; an empty string detaches it. The controller "
                  "is picked by the image's partition layout unless `hdd_ctl` says otherwise: a «Самара» "
                  "layout goes to the Samara controller (0177620–0177656, samara.rom in the floppy "
                  "controller, no memory board needed), anything else to the СМК-512 board (0177740–0177757, "
                  "installing the board and its smk512.rom firmware).",
        schema({{"machine", P("string", "Machine mode: \"auto\" (keep the machine, bk_load picks it by the program), \"bk10\" (БК-0010-01), \"bk10f\" (БК-0010: Фокал, МСТД, плёночная клавиатура) or \"bk11m\" (default: keep)")},
                {"ay", P("boolean", "AY-3-8910 on 0177714 on/off (default: keep)")},
                {"ay2", P("boolean", "Second AY (\"2AY\" board: TurboSound and Gryphon chip select) on/off (default: keep)")},
                {"covox", P("boolean", "Covox DAC on 0177714 on/off (default: keep)")},
                {"menestrel", P("boolean", "«Менестрель» (two КР580ВИ53 timers, 6 voices, on 0177714; takes the port from the Covox) on/off; its ROM menestrel_370.rom goes to 0140000 on bk10f or bk10 with МСТД (default: keep, initially off)")},
                {"menestrel5", P("boolean", "«Менестрель» switch in position «5»: the right timer's OUT2 raises IRQ2 (vector 0100, the ROM's clock) instead of sounding (default: keep, initially «6»)")},
                {"cpu_phase", P("integer", "CPU clock phase vs the 037 window, 0 or 1 (default: keep)")},
                {"smk", P("boolean", "СМК-512 memory board on/off (default: keep)")},
                {"disk", P("string", "Floppy image (.bkd/.img) to insert into drive 0 and boot; \"\" = eject (default: keep)")},
                {"disk_rw", P("boolean", "Insert the image writable (default false = read-only). With AZБК: the AZ0 image is written to its file (default: BK writes stay in memory)")},
                {"hdd", P("string", "Hard-disk image (.hdi) to attach as IDE master and boot; \"\" = detach (default: keep)")},
                {"hdd_rw", P("boolean", "Attach the HDD image writable (default false: BK writes stay in memory)")},
                {"hdd_ctl", P("string", "HDD controller: \"auto\" (by the image's layout), \"smk\" or \"samara\" (default: keep)")},
                {"az", P("boolean", "AZБК controller on/off (VGA 1024x768, 32 MB mapper, blitter, sound, disks from an SD-card directory; replaces СМК/floppy/HDD; boots its AZBOOT ROM). Default: keep")},
                {"az_sd", P("string", "AZБК SD-card directory with AZ.INI (default: <roms>/azbk, firmware 00019 without disks)")},
                {"az_unit0", P("string", "Disk image for AZ0 on top of AZ.INI's [DISKS] (\"\" = as in AZ.INI); with `disk` while AZ is on, the same")},
                {"az_rw", P("boolean", "AZ disk images and BK writes (EEPROM, files) go to the SD card itself (default false: disks in memory, the rest in the emulator's data dir)")},
                {"az_037", P("boolean", "BK-0010: the 037 modification (BK-0011M emulation, fast memory)")},
                {"az_nomon", P("boolean", "BK-0011M: the monitor modification (default true, as on the user's machine) — the BK's own BOS ROM at 0140000–0157777 is removed and the board supplies BOS (BIOS shows \"[nomon]\"); false = stock BOS ROM")},
                {"az_vga", P("boolean", "Show (and screenshot) the AZ VGA picture (true, default) or the BK's own screen")},
                {"az_net", P("string", "AZБК network card cable (ENC28J60 + firmware 00019 TCP/IP: DHCP, NTP, ping, HTTP, landisk, HOF): \"tap:NAME\", \"macvtap:NAME\" or \"/dev/tapN\"; \"\" = unplugged. MAC/DHCP/address come from AZ.INI [NETWORK]. Plugged live, no reinstall (default: keep)")},
                {"frames", P("integer", "Run this many frames after reset/boot (default 0)")}})));
    t.append(tool("bk_machine", "Show or switch the emulated machine and the machine mode. Without `machine` "
                  "it reports the current model (БК-0010-01 or БК-0011М), the mode, CPU clock, frame length, "
                  "AY / СМК-512 state and the inserted floppy. `machine` = \"auto\" (the default mode): "
                  "bk_load picks the machine by the program, and an already loaded program is reloaded on "
                  "its machine if that differs. With \"bk10\", \"bk10f\" or \"bk11m\" the mode becomes explicit "
                  "(programs are not checked any more) and it powers on that machine: "
                  "ROMs, 3/4 MHz clock, memory map and per-scanline rendering change, RAM is cleared and the CPU "
                  "starts from the ROM (switching to the current model does nothing). An inserted floppy stays "
                  "in drive A and is booted (BOS boots it on the 11M by itself). The AY chip follows the "
                  "machine's default (on for bk11m) unless `ay` is given; so do the second AY (`ay2`, \"2AY\" "
                  "board) and the Covox DAC (`covox`) — both on for bk11m by default.",
        schema({{"machine", P("string", "\"auto\", \"bk10\" (БК-0010-01), \"bk10f\" (БК-0010: Фокал, тесты МСТД, плёночная клавиатура, без СМК-512) or \"bk11m\" (БК-0011М); omit to just report")},
                {"ay", P("boolean", "AY-3-8910 on 0177714 on/off (default: the machine's default when switching, else keep)")},
                {"ay2", P("boolean", "Second AY (\"2AY\") on/off (default: the machine's default when switching, else keep)")},
                {"covox", P("boolean", "Covox DAC on 0177714 on/off (default: the machine's default when switching, else keep)")},
                {"menestrel", P("boolean", "«Менестрель» on 0177714 on/off (default: keep)")},
                {"frames", P("integer", "Run this many frames after switching (default 0)")}})));
    t.append(tool("bk_run", "Run frames (with the frame interrupt on bk11m) until a breakpoint, HALT, or the frame "
                  "limit. `input` scripts keyboard/joystick over time, so a whole control sequence "
                  "is reproducible in ONE call — e.g. "
                  "[{\"frame\":0,\"joy\":\"right\"},{\"frame\":25,\"joy\":\"right+fire1\"},{\"frame\":40,\"release_joy\":true}].",
        schema({{"max_frames", P("integer", "Max frames to run (default 200 = ~4 s)")},
                {"input", P("array", "Input timeline: objects {frame, key|code, release_key, "
                                     "joy|joy_bits, release_joy}; frame is 0-based from the start of this run")},
                {"live_vga", P("boolean", "AZБК: draw the VGA frame line by line during this run, as the GUI "
                                          "window does (default: on demand only) — for host-speed checks")}})));
    t.append(tool("bk_run_until", "Run until PC reaches an address/symbol (or a breakpoint / tick limit).",
        schema({{"addr", addrArg}, {"max_ticks", P("integer", "CPU-tick limit (default 20000000)")}}, {"addr"})));
    t.append(tool("bk_step", "Execute N single instructions.",
        schema({{"count", P("integer", "Instruction count (default 1)")}})));
    t.append(tool("bk_step_over", "Step one instruction, stepping over JSR/EMT calls.", schema({})));
    t.append(tool("bk_step_out", "Run until the current subroutine or interrupt handler returns to its caller (finish): "
        "stops on the first control transfer that raises SP above the frame level (RTS/RTI/RTT/MARK/JMP @(SP)+); "
        "needs no call history. Stops on breakpoints too.",
        schema({{"max_ticks", P("integer", "CPU-tick limit (default 20000000)")}})));
    t.append(tool("bk_regs", "Read the CPU registers R0-R7, SP, PC and PSW (with flags).", schema({})));
    t.append(tool("bk_set_reg", "Set a register (R0..R7, SP, PC, PSW).",
        schema({{"name", P("string", "R0..R7 / SP / PC / PSW")}, {"value", P("string", "New value")}}, {"name", "value"})));
    t.append(tool("bk_read_mem", "Read memory as octal words (or bytes).",
        schema({{"addr", addrArg}, {"len", P("integer", "Number of bytes (default 32)")},
                {"format", P("string", "words|bytes (default words)")},
                {"az_addr", P("string", "Instead of addr: a byte address in the AZБК's 32 MB (page = addr >> 12), words only")}})));
    t.append(tool("bk_write_mem", "Write words or bytes to memory. Addresses in the I/O page "
                  "(>= 0177600) go THROUGH THE BUS by default, so the device actually sees the "
                  "write (e.g. poking 0177712 restarts the timer); ordinary memory is written "
                  "directly, bypassing ROM protection so you can patch ROM. `bus` overrides.",
        schema({{"addr", addrArg}, {"words", P("array", "Array of 16-bit words")},
                {"bytes", P("array", "Array of bytes")},
                {"bus", P("boolean", "Force writing through the bus (true) or straight into "
                                     "memory (false); default: auto by address")},
                {"az_addr", P("string", "Instead of addr: a byte address in the AZБК's 32 MB (`words` only)")}})));
    t.append(tool("bk_disasm", "Disassemble instructions.",
        schema({{"addr", P("string", "Address/symbol, or 'pc' for the current PC (default pc)")},
                {"count", P("integer", "Instruction count (default 16)")}})));
    t.append(tool("bk_break", "Set a breakpoint at an address/symbol, optionally conditional: it "
                  "only stops when `when` holds. Syntax: 'Rn OP v', '@addr OP v' (word) or "
                  "'@addr.b OP v' (byte); OP is == != < > >= <=.",
        schema({{"addr", addrArg}, {"when", P("string", "Optional condition, e.g. 'R0==5' or '@035120.b>3'")}}, {"addr"})));
    t.append(tool("bk_unbreak", "Remove a breakpoint (or all).",
        schema({{"addr", addrArg}, {"all", P("boolean", "Remove all breakpoints")}})));
    t.append(tool("bk_breakpoints", "List active breakpoints.", schema({})));
    t.append(tool("bk_key", "Press a BK-0010 key. Prefer `key` with a NAME (enter, space, left, right, "
                  "up, down, backspace, delete, f1..f9, рус, лат; membrane-keyboard keys граф, зап, стир, уст таб, сбр таб, гт, в начало, вверх-влево…) or a single character — including "
                  "Cyrillic, for which the РУС/ЛАТ switch is inserted automatically. "
                  "АР2 combos: \"ар2+X\" (or ar2+/alt+), e.g. \"ар2+;\" toggles 32/64 columns, "
                  "\"ар2+!\" red, \"ар2+\\\"\" green (АР2/●/1, АР2/●/2) — the key code with bit 0200, "
                  "delivered via vector 0274. "
                  "Games that poll the physical key-held bit (0177716, e.g. Digger's movement) only "
                  "register input WHILE HELD: use frames=N (press, run N frames, release) to drive "
                  "them in one call, or hold=true plus a separate bk_run. The bit goes low only AFTER the "
                  "keyboard interrupt (RC debounce, ~11 ms), so hold >= 2 frames.",
        schema({{"key", P("string", "Key name or a single character — the recommended form. "
                                  "Special: \"стоп\"/\"stop\" is the BK STOP key — not a KOI-7 code but a "
                                  "non-maskable interrupt through vector 4 (same as HALT/bus hang)")},
                {"code", P("string", "Raw KOI-7 code. QUOTE octal values (\"012\"=Enter, \"040\"=Space, "
                                     "\"031\"=right, \"010\"=left, \"032\"=up, \"033\"=down); a bare "
                                     "JSON integer is DECIMAL (12 means 000014 = СБР, not Enter)")},
                {"hold", P("boolean", "Keep the key physically down afterwards (default false)")},
                {"frames", P("integer", "Hold and run this many frames, then release (default 0 = do not run)")},
                {"release_frames", P("integer", "Extra frames to run after releasing (default 0)")}}, {})));
    t.append(tool("bk_joystick", "Drive the joystick on the parallel port 0177714 (active high). "
                  "Buttons are named per the selected layout, which is STICKY (set it once). "
                  "Layouts: standard (Джойвокс/gid, default) | breakhouse | swcorp | klad2. "
                  "The value stays set until changed (like a physically held stick), because games "
                  "sample the port once per THEIR frame, which is longer than an emulator frame — use "
                  "frames=N to hold it for N frames and auto-release, or release=true to clear it.",
        schema({{"layout", P("string", "standard|breakhouse|swcorp|klad2 — sticky for later calls")},
                {"buttons", P("string", "e.g. \"up+fire1\", \"вправо\", or bit0..bit15 for raw bits "
                                        "(also accepts an array of names)")},
                {"bits", P("string", "Raw port value, OR-ed with `buttons` (quote octal: \"02000\")")},
                {"add", P("boolean", "OR into the current port value instead of replacing it")},
                {"release", P("boolean", "Clear the port to 0")},
                {"frames", P("integer", "Run this many frames with the value applied (default 0 = just set it)")},
                {"hold", P("boolean", "Keep the value after `frames` (default false = auto-release)")}})));
    t.append(tool("bk_joy_probe", "Find out which 0177714 bits a game reacts to (i.e. its joystick "
                  "layout) empirically: for each bit — checkpoint, set the bit, run, diff RAM against "
                  "a no-input reference run, roll back. A small ± delta is usually horizontal "
                  "movement, a large one vertical (one screen line). The machine state is restored.",
        schema({{"bits", P("integer", "How many low bits to probe (default 8, max 16)")},
                {"frames", P("integer", "Frames to run per bit (default 10)")},
                {"start", addrArg}, {"end", addrArg},
                {"max", P("integer", "Max changed cells to list per bit (default 8)")}})));
    t.append(tool("bk_screenshot", "Render the BK screen and return it as an inline PNG image (so you "
                  "can see it directly); optionally run frames first and/or write it to a file. "
                  "GigaScreen: a pixel whose colour alternates every frame (A, B, A — a program flipping "
                  "screen pages or palettes each frame) is shown as the eye sees it on a CRT, the two "
                  "colours mixed in linear light; `raw` gives the frame as drawn.",
        schema({{"path", P("string", "Optional output PNG path")},
                {"frames", P("integer", "Run this many frames before the shot (default 0)")},
                {"mono", P("boolean", "512x256 monochrome (default false=colour)")},
                {"raw", P("boolean", "The last frame as drawn, without GigaScreen mixing (default false)")},
                {"tv", P("boolean", "With AZБК: the BK's own screen instead of the AZ VGA picture")}})));
    t.append(tool("bk_audio", "Capture the emulator's sound output (piezo 0177716, AY in ABC stereo — A left, "
                  "B centre, C right with GID's panning — and Covox, stereo on word writes as on the "
                  "Multizvuk card) as 44100 Hz STEREO PCM and report peak/RMS per channel, an ASCII "
                  "envelope and the piezo TONE breakdown (frequency + duration per segment, derived from "
                  "the speaker edges — exact, not guessed from the PCM). Returns the WAV inline as audio "
                  "content when the client protocol supports it; `path` also writes it to disk, `raw_ms` "
                  "dumps raw int16 L/R pairs.",
        schema({{"path", P("string", "Optional output WAV path")},
                {"frames", P("integer", "frames to run while capturing (default 100 = 2 s)")},
                {"run", P("boolean", "false = do not run, just drain what is already buffered (~250 ms)")},
                {"input", P("array", "Input timeline while capturing, same format as bk_run")},
                {"raw_start_ms", P("integer", "Start of the raw-sample dump window")},
                {"raw_ms", P("integer", "Length of the raw-sample dump window in ms (max 200)")},
                {"inline", P("boolean", "Force the inline audio block on/off (default: auto by protocol version)")}})));
    t.append(tool("bk_state_save", "Save full emulator state (RAM, CPU, devices, input) to a file, or "
                  "to a named in-memory slot for quick A/B checkpoints.",
        schema({{"path", P("string", "Path")}, {"slot", P("string", "In-memory slot name (instead of path)")}})));
    t.append(tool("bk_state_load", "Restore full emulator state from a file or an in-memory slot.",
        schema({{"path", P("string", "Path")}, {"slot", P("string", "In-memory slot name (instead of path)")}})));
    t.append(tool("bk_symbols", "Load a symbol table from a linker .map file (enables symbol names in break/read/disasm).",
        schema({{"path", P("string", "Path to the .map file")}}, {"path"})));
    t.append(tool("bk_hotspots", "List the most-executed instructions (hot code) from the trace.",
        schema({{"count", P("integer", "How many (default 20)")}})));
    t.append(tool("bk_watch", "Set a data watchpoint: stop the next bk_run/bk_run_until when an "
                  "address is read and/or written. Great for finding who touches a variable.",
        schema({{"addr", addrArg},
                {"mode", P("string", "read|write|rw (default write)")}}, {"addr"})));
    t.append(tool("bk_unwatch", "Remove a data watchpoint (or all).",
        schema({{"addr", addrArg}, {"all", P("boolean", "Remove all watchpoints")}})));
    t.append(tool("bk_watchpoints", "List active data watchpoints.", schema({})));
    t.append(tool("bk_backtrace", "Reconstruct the call stack at the current PC by scanning the "
                  "hardware stack (R6) for return addresses left by JSR. Shows how execution got here.",
        schema({{"depth", P("integer", "Max frames to report (default 24)")}})));
    t.append(tool("bk_search_mem", "Search memory for a value or string. Give ONE of: word, byte, "
                  "bytes (array), or text. Returns matching octal addresses.",
        schema({{"word", P("string", "16-bit word to find (dec/hex/octal)")},
                {"byte", P("string", "single byte to find")},
                {"bytes", P("array", "sequence of bytes to find")},
                {"text", P("string", "ASCII/KOI-7 string to find")},
                {"start", addrArg}, {"end", addrArg},
                {"max", P("integer", "Max hits to list (default 64)")}})));
    t.append(tool("bk_diff_mem", "Find changed memory. action=save snapshots RAM; action=diff lists "
                  "cells that changed since the snapshot. Snapshot before an action (e.g. a keypress), "
                  "diff after, to locate the variable it changed.",
        schema({{"action", P("string", "save|diff (default diff)")},
                {"start", addrArg}, {"end", addrArg},
                {"max", P("integer", "Max changed cells to list (default 64)")}})));
    t.append(tool("bk_type", "Type a string through the keyboard (a few frames per character, like "
                  "real typing), holding each key down so games that poll 0177716 see it. Cyrillic "
                  "works — the РУС/ЛАТ switch codes are inserted automatically, checked against the real "
                  "case flag of the BK-0010 monitor / BOS before every letter. Newline = Enter.",
        schema({{"text", P("string", "String to type")},
                {"hold_frames", P("integer", "Frames each key stays held (default 2)")},
                {"gap_frames", P("integer", "Frames after each release before the next key (default 2). "
                                             "While the BK-0010 monitor runs the keyboard, each key also waits "
                                             "until the program is back in EMT 6 (its entry drops an earlier key)")},
                {"max_frames", P("integer", "Frame budget (default 600)")}}, {"text"})));
    t.append(tool("bk_callers", "List subroutines that call a function (from the recorded call edges), "
                  "with call counts.", schema({{"addr", addrArg}}, {"addr"})));
    t.append(tool("bk_callees", "List subroutines called from within a function, with call counts.",
        schema({{"addr", addrArg}}, {"addr"})));
    t.append(tool("bk_frames", "Report game-frame timing from the programmable timer: frame count, "
                  "average/min/max duration (ms), frame rate and jitter.", schema({})));
    t.append(tool("bk_coverage", "Code-coverage summary from the trace: how many instructions ran, "
                  "and the largest un-executed gaps in a range (find dead / untested code).",
        schema({{"start", addrArg}, {"end", addrArg}, {"gaps", P("integer", "How many gaps to list (default 12)")}})));
    t.append(tool("bk_profile", "Export the call profile as Brendan-Gregg folded stacks to a file "
                  "(open in speedscope / flamegraph.pl). Weight = self CPU ticks. With frames=N the "
                  "profile is cleared first and covers only the next N frames.",
        schema({{"path", P("string", "Output .folded path")},
                {"frames", P("integer", "Profile only the next N frames (clears first, then runs)")},
                {"input", P("array", "Input timeline while running, same format as bk_run")}}, {"path"})));
    t.append(tool("bk_calltree", "Calling-context tree as text: inclusive % / self % / inclusive ticks "
                  "per call path, children sorted by cost, plus a flat top of functions by self time. "
                  "With frames=N the profile is cleared first and covers only the next N frames.",
        schema({{"depth", P("integer", "Max tree depth (default 8)")},
                {"min_pct", P("number", "Hide subtrees below this inclusive % (default 1.0)")},
                {"addr", addrArg},
                {"flat", P("integer", "Flat top-N by self time (default 10, 0 = off)")},
                {"frames", P("integer", "Profile only the next N frames (clears first, then runs)")},
                {"input", P("array", "Input timeline while running, same format as bk_run")}})));
    t.append(tool("bk_profile_reset", "Clear the profile (call-tree ticks and bk_hotspots counters) "
                  "keeping the current call stack, to profile from this point on.", schema({})));
    t.append(tool("bk_vram", "Render the screen as ASCII art so you can 'see' it without a PNG. "
                  "mode=ascii (default) downsamples the whole screen by luminance and reports the "
                  "non-black pixel count / bounding box. mode=index prints the exact 2-bit palette "
                  "index per BK pixel from video RAM for a x/y/w/h window — use it to read a sprite "
                  "bitmap precisely (no scroll, no pixel doubling).",
        schema({{"mode", P("string", "ascii|index (default ascii)")},
                {"width", P("integer", "ascii mode: output width in characters (default 64)")},
                {"x", P("integer", "index mode: left BK pixel column (default 0)")},
                {"y", P("integer", "index mode: top line (default 0)")},
                {"w", P("integer", "index mode: width in BK pixels (default 64)")},
                {"h", P("integer", "index mode: height in lines (default 32)")},
                {"mono", P("boolean", "Interpret as 512x256 mono (default false=colour)")}})));
    t.append(tool("bk_ocr", "READ THE TEXT off the BK screen. Splits the screen into character "
                  "cells and matches each against the monitor ROM character generator, so menus, "
                  "prompts and score lines come back as real UTF-8 text (Cyrillic included) "
                  "instead of ASCII art. Handles both BK text modes — narrow (64 chars/line, 8x10 "
                  "cell) and wide (32 chars/line, 16x10 cell, where each glyph bit is doubled; "
                  "this is also the colour mode) — and auto-detects the mode and the vertical "
                  "offset of the text grid. A game with its OWN font: point font_addr at its glyph "
                  "table. Unusual cell widths: set cell_w / glyph_w / cell_h.",
        schema({{"mode", P("string", "auto (default) | narrow (64 cols) | wide (32 cols)")},
                {"frames", P("integer", "Run this many frames before reading (default 0)")},
                {"x", P("integer", "Left edge of the character grid in screen pixels (default 0)")},
                {"y", P("integer", "Top edge in scanlines; omit to auto-detect (monitor text starts "
                                   "at 16, below the 16-line service row)")},
                {"cols", P("integer", "Grid width in cells (default: as many as fit)")},
                {"rows", P("integer", "Grid height in cells (default: as many as fit)")},
                {"cell_w", P("integer", "Horizontal cell pitch in pixels (default 8 narrow / 16 wide)")},
                {"cell_h", P("integer", "Cell height in scanlines (default 10)")},
                {"glyph_w", P("integer", "How many glyph bits to compare (default 8)")},
                {"tolerance", P("integer", "Max mismatching pixels per cell (default 6; 0 = exact)")},
                {"inverse", P("boolean", "Also recognise inverted cells, e.g. the cursor (default true)")},
                {"font_addr", P("string", "Custom glyph table address (default 0112036 = monitor ROM)")},
                {"font_base", P("string", "Code of the first glyph in a custom table (default 020)")},
                {"font_count", P("integer", "Glyph count in a custom table")},
                {"codes", P("boolean", "Also dump the octal screen code of every cell")}})));
    t.append(tool("bk_tape", "Tape recorder with a .WAV cassette. Its signal (after an input comparator model) "
                  "goes to bit 5 of 0177716 in emulated time and is read by the ROM tape driver (BK-0010 monitor "
                  "EMT 36, BK-0011M BOS) or by a program's own loader (e.g. the Maxim turbo loader that "
                  "thesands.ru converter WAVs carry). While a cassette is inserted EMT 36 is NOT intercepted "
                  "(no host-file I/O): files come from the tape. The tape starts by itself when the ROM tape "
                  "driver begins reading (autostart, as if PLAY were pressed then) and pauses when the driver "
                  "switches the motor off; use play for loaders that do not use the ROM; remote=true gates the "
                  "tape by the motor bit 7 of 0177716 (a recorder with remote control). Actions: status "
                  "(default), list (catalogue decoded from the signal like the ROM driver does: name, address, "
                  "length, checksum, time, standard or Maxim turbo), insert (`path`, optional play), eject, "
                  "play, stop, rewind, seek (`file` N from 1 or `seconds`), run (run frames while the tape "
                  "loads: until it stops after moving, at most `frames`, default 6000; type the load command "
                  "first, e.g. МАГ + name in the BK-0010 start monitor), save (`file` N as a .BIN to `path`). "
                  "To load a program from a .wav instantly, use bk_load with the .wav (x.wav#N = file N).",
        schema({{"action", P("string", "status|list|insert|eject|play|stop|rewind|seek|run|save (default status)")},
                {"path", P("string", "insert: the .wav; save: output .BIN")},
                {"file", P("integer", "seek/save: file number on the tape, from 1")},
                {"seconds", P("number", "seek: position in seconds")},
                {"frames", P("integer", "run: frame limit (default 6000)")},
                {"play", P("boolean", "insert: press PLAY right away")},
                {"remote", P("boolean", "Remote control: the motor bit gates the tape (default false)")},
                {"autostart", P("boolean", "Start the tape when the ROM driver reads it (default true)")},
                {"invert", P("boolean", "Invert the signal polarity (default false)")}})));
    t.append(tool("bk_mouse", "Mouse «Марсианка» (УВК-01, МОКБ «Марс»), a ball manipulator on the parallel port "
                  "0177714 (OR-ed with the joystick). Read bits: 001 up, 002 right, 004 down, 010 left, 040 left "
                  "button, 0100 right button. The ball's direction flip-flops stay set while steps are pending; "
                  "the program clears them with a falling edge of bit 3 of a write to 0177714 (its «СБРОС», as "
                  "CSI-DOS does: read, CLR, MOV #10), one step per axis per edge; a program that never gives "
                  "that edge (reads it as a joystick) uses up a step one frame after a read that saw it. `enable` plugs it in (off by default); "
                  "dx/dy add ball steps (dx>0 right, dy>0 down; at most 64 pending per axis, as the GUI caps "
                  "a fast hand); left/right set the buttons (sticky until "
                  "changed or `release`); frames runs that many frames afterwards.",
        schema({{"enable", P("boolean", "Plug the mouse in / out (default: keep)")},
                {"dx", P("integer", "Ball steps along X (>0 right)")},
                {"dy", P("integer", "Ball steps along Y (>0 down)")},
                {"left", P("boolean", "Left button held")},
                {"right", P("boolean", "Right button held")},
                {"release", P("boolean", "Release both buttons")},
                {"frames", P("integer", "Run this many frames afterwards (default 0)")}})));
    t.append(tool("bk_emt_log", "List intercepted EMT 36 tape/disk file operations (which files the "
                  "game loaded/saved, load address, length, and result). Useful for multi-part loaders.",
        schema({{"count", P("integer", "How many recent ops to show (default 40)")}})));
    t.append(tool("bk_xrefs", "Cross-references from the recorded control-flow edges: who calls/jumps/"
                  "branches TO an address, and where it goes FROM there, with counts; plus static "
                  "references (every word of memory tried as an instruction, like the GUI debugger's X) "
                  "that also show branches not executed yet.",
        schema({{"addr", addrArg}}, {"addr"})));
    t.append(tool("bk_io_state", "Decode the current I/O-register state (keyboard, scroll, timer, "
                  "joystick port decoded under the active layout, system/speaker) — a hardware snapshot. "
                  "With the AZБК controller: its mapper windows, 0177346, video mode and layers, blitter, "
                  "DMA/Covox/AY, the disk controller and the mounted AZn images.",
        schema({})));
    t.append(tool("bk_io_log", "Log accesses to the I/O registers (0177600..0177776) with the PC of "
                  "the accessing instruction. enable=true starts capture (clears first), enable=false "
                  "stops; call with no args to dump. Polling the joystick or the keyboard is a READ, "
                  "so set reads=true — and pair it with addr, because the monitor polls the keyboard "
                  "continuously and would flood the buffer. "
                  "E.g. {\"enable\":true,\"reads\":true,\"addr\":\"0177714\"} finds the code that reads the joystick.",
        schema({{"enable", P("boolean", "Start (true) / stop (false) capture")},
                {"reads", P("boolean", "Also log reads (default false = writes only)")},
                {"addr", P("string", "Only log this register (recommended with reads=true)")},
                {"cap", P("integer", "Ring-buffer size (default 2048)")},
                {"count", P("integer", "How many recent entries to dump (default 60)")}})));
    return t;
}

// ---------------------------------------------------------------------------
// address / symbol resolution
// ---------------------------------------------------------------------------
bool McpServer::resolveAddr(const QJsonObject& args, const char* key, uint16_t& out, QString& err) {
    QJsonValue v = args.value(key);
    if (v.isString()) {
        QString s = v.toString().trimmed();
        if (s.compare("pc", Qt::CaseInsensitive) == 0) { out = board_.cpu().pc(); return true; }
        uint16_t sa;
        if (symAddrOf(s.toStdString(), sa)) { out = sa; return true; }
    }
    long n;
    if (parseNumber(v, n)) { out = (uint16_t)(n & 0xFFFF); return true; }
    err = QString("cannot resolve address/symbol '%1'").arg(v.toString());
    return false;
}

// Имена — общая таблица платы (как у отладчика GUI): свои из bk_symbols, под ними —
// имена ПЗУ контроллера дисковода (roms/*.sym), пока оно на шине.
const std::string* McpServer::symAt(uint16_t a) const { return board_.symbols().nameAt(a); }

bool McpServer::symAddrOf(const std::string& name, uint16_t& a) const {
    return board_.symbols().addrOf(name, a);
}

// ---------------------------------------------------------------------------
// formatting helpers
// ---------------------------------------------------------------------------
QString McpServer::regsText() {
    const auto& c = board_.cpu();
    auto flag = [&](uint16_t m, char ch) { return (c.psw & m) ? ch : '-'; };
    QString f = QString("%1%2%3%4%5")
        .arg(flag(bk::Cpu::CC_T, 'T')).arg(flag(bk::Cpu::CC_N, 'N')).arg(flag(bk::Cpu::CC_Z, 'Z'))
        .arg(flag(bk::Cpu::CC_V, 'V')).arg(flag(bk::Cpu::CC_C, 'C'));
    QString s;
    for (int i = 0; i < 6; ++i) s += QString("R%1=%2  ").arg(i).arg(oct6(c.r[i]));
    s += QString("SP=%1  PC=%2\nPSW=%3 [%4]  %5")
        .arg(oct6(c.r[6])).arg(oct6(c.r[7])).arg(oct6(c.psw)).arg(f)
        .arg(c.halted() ? "HALTED" : "running");
    // symbol at PC, if known
    const std::string* it = symAt(c.r[7]);
    if (it) s += QString("  ; PC=<%1>").arg(QString::fromStdString(*it));
    return s;
}

QString McpServer::disasmText(uint16_t addr, int count) {
    const bk::Memory& mem = board_.memory();
    QString out;
    for (int i = 0; i < count; ++i) {
        bk::DisasmLine d = bk::disasm(mem, addr, &board_.symbols());
        QString mark = (addr == board_.cpu().pc()) ? ">" : (board_.hasBreakpoint(addr) ? "*" : " ");
        QString sym; const std::string* it = symAt(addr);
        if (it) sym = QString(" <%1>").arg(QString::fromStdString(*it));
        out += QString("%1%2%3  %4\n").arg(mark).arg(oct6(addr)).arg(sym).arg(QString::fromStdString(d.text));
        addr += d.words * 2;
    }
    return out;
}

// ---------------------------------------------------------------------------
// ввод и прогон кадров (общая машинка для bk_run / bk_key / bk_joystick / …)
// ---------------------------------------------------------------------------
McpServer::RunOutcome McpServer::runFrames(int maxFrames, const std::vector<InputStep>& script,
                                           const std::function<void()>& afterFrame,
                                           const std::function<bool()>& stopWhen) {
    RunOutcome out;
    if (maxFrames < 0) maxFrames = 0;
    size_t si = 0;
    while (out.frames < maxFrames) {
        // Применить шаги сценария, назначенные на этот кадр (сценарий отсортирован).
        while (si < script.size() && script[si].frame <= out.frames) {
            const InputStep& s = script[si++];
            if (s.hasJoy)     board_.setJoystick(s.joy);
            if (s.hasKey)   { board_.pressKey(s.key); board_.setKeyHeld(true); }
            if (s.releaseKey) board_.setKeyHeld(false);
        }
        board_.runFrame();
        ++out.frames;
        if (afterFrame) afterFrame();
        if (board_.breakHit()) {
            if (board_.watchHit()) {
                out.reason = "watchpoint";
                out.extra = QString("\nWatch %1 %2 by PC=%3  %4")
                    .arg(oct6(board_.watchAddr())).arg(board_.watchWrite() ? "WRITE" : "READ")
                    .arg(oct6(board_.watchPc()))
                    .arg(QString::fromStdString(bk::disasm(board_.memory(), board_.watchPc()).text));
            } else out.reason = "breakpoint";
            board_.clearBreakHit();
            break;
        }
        if (board_.cpu().halted()) { out.reason = "halted"; break; }
        if (stopWhen && stopWhen()) { out.reason = "tape"; break; }
    }
    return out;
}

QString McpServer::runText(const RunOutcome& r) {
    return QString("Stopped (%1) after %2 frames.%3").arg(r.reason).arg(r.frames).arg(r.extra);
}

// Разложить меандр динамика на сегменты постоянной высоты. Считаем период по
// каждой ПАРЕ фронтов (t[i+2]-t[i]) — это устойчиво к неравной скважности; соседние
// периоды в пределах ±12% сливаются в один тон. Пауза длиннее 30 мс — тишина.
QString McpServer::toneReport(uint64_t tick0) const {
    const auto& log = board_.speakerLog();
    std::vector<uint64_t> t;
    for (const auto& e : log)
        if (e.tick >= tick0) t.push_back(e.tick);
    if (t.size() < 3)
        return QString("тоны: фронтов динамика %1 — звук не формировался%2")
            .arg(t.size())
            .arg(board_.speakerLogOn() ? QString() : QString(" (лог фронтов выключен)"));

    const double tickHz = board_.cpuFreqHz();          // такт ЦП, Гц (3 или 4 МГц)
    const uint64_t silenceTicks = (uint64_t)(0.030 * tickHz);
    struct Seg { uint64_t start, end; double freqSum; int n; bool silence; };
    std::vector<Seg> segs;
    auto push = [&](uint64_t a, uint64_t b, double f, bool sil) {
        if (!segs.empty() && segs.back().silence == sil &&
            (sil || std::abs(segs.back().freqSum / segs.back().n - f) <=
                        0.12 * (segs.back().freqSum / segs.back().n))) {
            segs.back().end = b;
            segs.back().freqSum += f;
            ++segs.back().n;
            return;
        }
        segs.push_back({a, b, f, 1, sil});
    };
    for (size_t i = 0; i + 2 < t.size(); ++i) {
        const uint64_t gap1 = t[i + 1] - t[i], gap2 = t[i + 2] - t[i + 1];
        if (gap1 > silenceTicks) { push(t[i], t[i + 1], 0, true); continue; }
        // Пауза во второй половине: период через неё считать нельзя — она станет
        // сегментом тишины на следующей итерации.
        if (gap2 > silenceTicks) continue;
        const uint64_t period = gap1 + gap2;
        if (!period) continue;
        push(t[i], t[i + 2], tickHz / (double)period, false);
    }

    QString out = "тоны (по фронтам 0177716, бит 6):\n";
    int shown = 0;
    for (const Seg& s : segs) {
        const double durMs = (s.end - s.start) * 1000.0 / tickHz;
        if (durMs < 8.0) continue;                     // мелкие огрызки не показываем
        if (++shown > 40) { out += "  … (список обрезан)\n"; break; }
        const double at = (s.start - tick0) * 1000.0 / tickHz;
        if (s.silence) out += QString("  %1 мс: тишина %2 мс\n").arg(at, 8, 'f', 1).arg(durMs, 0, 'f', 1);
        else out += QString("  %1 мс: %2 Гц, %3 мс\n")
                        .arg(at, 8, 'f', 1).arg(s.freqSum / s.n, 0, 'f', 0).arg(durMs, 0, 'f', 1);
    }
    if (!shown) out += "  (сегментов длиннее 8 мс нет — короткие щелчки/шум)\n";
    return out;
}

// Разобрать key/code в последовательность кодов КОИ-7. Имя клавиши («enter»,
// «вправо», «рус») ищется в таблице ядра; иначе строка кодируется как текст, и
// тогда перед кириллицей/латиницей может появиться префикс РУС/ЛАТ (016/017).
bool McpServer::resolveKey(const QJsonObject& args, std::vector<uint16_t>& codes,
                           bool& present, QString& warn, QString& err) {
    codes.clear();
    present = false;
    if (args.contains("key")) {
        const QString ks = args.value("key").toString();
        if (ks.isEmpty()) { err = "пустое имя клавиши"; return false; }
        const std::string kstd = ks.toStdString();
        uint16_t c = bk::bkKeyByName(kstd);
        if (c == bk::BK_KEY_NONE) c = bk::bkAr2Key(kstd);
        const std::string kn = bk::normName(kstd);
        if (kn == "ар2" || kn == "ar2" || kn == "ap2" || kn == "alt") {
            err = "АР2 — модификатор без своего кода: передайте её вместе с клавишей, "
                  "например \"ар2+;\" (32/64 символа)";
            return false;
        }
        if (c != bk::BK_KEY_NONE) {
            codes.push_back(c);
        } else if (ks.size() == 1) {
            // Одиночный символ: кодируем как текст (для кириллицы добавится РУС/ЛАТ).
            syncCyrState();
            codes = bk::bkEncodeText(ks.toStdString(), cyrState_);
            if (codes.empty()) { err = "непредставимый символ: '" + ks + "'"; return false; }
        } else {
            err = "неизвестная клавиша '" + ks + "' (имя из списка: enter, space, left, right, "
                  "up, down, backspace, delete, home, tab, f1..f9, повт, кт, блок ред, шаг, рус, лат, граф, зап, стир, уст таб, сбр таб, гт, в начало, вверх-влево, вверх-вправо, вниз-влево, вниз-вправо — "
                  "либо ОДИН символ, с АР2 — \"ар2+клавиша\"; для строки используйте bk_type)";
            return false;
        }
        present = true;
        return true;
    }
    if (args.contains("code")) {
        long n;
        if (!parseNumber(args.value("code"), n)) { err = "плохое значение code"; return false; }
        // Голое JSON-число — ДЕСЯТИЧНОЕ. Коды БК принято писать восьмерично, так что
        // {"code":12} даёт 000014 (СБР), а не 000012 (ВВОД) — предупреждаем.
        if (args.value("code").isDouble() && n > 7) {
            const QString dec = QString::number(n);
            bool allOctDigits = true;
            for (QChar ch : dec) if (ch < '0' || ch > '7') { allOctDigits = false; break; }
            if (allOctDigits) {
                bool ok = false;
                const long asOct = dec.toLong(&ok, 8);
                if (ok && asOct != n)
                    warn = QString("\nвнимание: code=%1 разобран как ДЕСЯТИЧНОЕ (=%2). "
                                   "Если нужен код КОИ-7 %3 — передайте строку \"0%3\".")
                               .arg(dec).arg(oct6((uint16_t)n)).arg(dec);
            }
        }
        codes.push_back((uint16_t)(n & 0xFFFF));
        present = true;
        return true;
    }
    return true;   // ни key, ни code — это не ошибка (отпускание клавиши)
}

// Разобрать buttons/bits/add/release в значение параллельного порта 0177714.
bool McpServer::resolveJoy(const QJsonObject& args, uint16_t& value, bool& present, QString& err) {
    present = false;
    value = 0;
    if (args.value("release").toBool(false)) { present = true; return true; }
    QString spec;
    const QJsonValue bv = args.value("buttons");
    if (bv.isArray()) {
        QStringList parts;
        for (const auto& e : bv.toArray()) parts << e.toString();
        spec = parts.join('+');
    } else if (bv.isString()) {
        spec = bv.toString();
    }
    if (!spec.trimmed().isEmpty()) {
        std::string e2;
        const uint16_t m = bk::joyMask(joyStd_, spec.toStdString(), &e2);
        if (!e2.empty()) {
            err = QString::fromStdString(e2) +
                  " (допустимо: up/down/left/right, fire1..fire5, button5, bit0..bit15, "
                  "и русские варианты: вверх/вниз/влево/вправо/огонь)";
            return false;
        }
        value |= m;
        present = true;
    }
    if (args.contains("bits")) {
        long n;
        if (!parseNumber(args.value("bits"), n)) { err = "плохое значение bits"; return false; }
        value |= (uint16_t)(n & 0xFFFF);
        present = true;
    }
    if (present && args.value("add").toBool(false)) value |= board_.joystick();
    return true;
}

// Сценарий ввода для bk_run: массив {frame, key|code, release_key, joy|joy_bits, release_joy}.
bool McpServer::parseInputScript(const QJsonArray& arr, std::vector<InputStep>& out, QString& err) {
    out.clear();
    for (const auto& e : arr) {
        if (!e.isObject()) { err = "элемент input должен быть объектом"; return false; }
        const QJsonObject o = e.toObject();
        InputStep s;
        s.frame = o.value("frame").toInt(0);
        if (s.frame < 0) s.frame = 0;

        std::vector<uint16_t> codes;
        bool hasKey = false;
        QString warn;
        if (!resolveKey(o, codes, hasKey, warn, err)) return false;
        if (hasKey && !codes.empty()) {
            // Префиксы РУС/ЛАТ (если есть) подаются отдельными шагами: регистр кода
            // хранит ровно один код, поэтому между ними нужен кадр.
            for (size_t i = 0; i + 1 < codes.size(); ++i) {
                InputStep p;
                p.frame = s.frame + (int)i;
                p.hasKey = true;
                p.key = codes[i];
                out.push_back(p);
            }
            s.frame += (int)codes.size() - 1;
            s.hasKey = true;
            s.key = codes.back();
        }
        if (o.value("release_key").toBool(false)) s.releaseKey = true;

        if (o.value("release_joy").toBool(false)) { s.hasJoy = true; s.joy = 0; }
        else if (o.contains("joy") || o.contains("joy_bits")) {
            QJsonObject jo;
            if (o.contains("joy")) jo["buttons"] = o.value("joy");
            if (o.contains("joy_bits")) jo["bits"] = o.value("joy_bits");
            uint16_t v = 0; bool have = false;
            if (!resolveJoy(jo, v, have, err)) return false;
            s.hasJoy = true;   // "none"/пусто -> 0 (отпустить)
            s.joy = v;
        }
        out.push_back(s);
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const InputStep& a, const InputStep& b) { return a.frame < b.frame; });
    return true;
}

// ---------------------------------------------------------------------------
// tool dispatch
// ---------------------------------------------------------------------------
// Таблица инструментов: имя → обработчик. Список имён — BK_MCP_TOOLS в McpServer.h;
// описания и схемы аргументов — toolDefs(), их соответствие сверяет конструктор.
QJsonObject McpServer::callTool(const QString& name, const QJsonObject& args) {
    using Handler = QJsonObject (McpServer::*)(const QJsonObject&);
    static const std::map<QString, Handler> table = {
#define BK_MCP_HANDLER(n) {#n, &McpServer::tool_##n},
        BK_MCP_TOOLS(BK_MCP_HANDLER)
#undef BK_MCP_HANDLER
    };
    const auto it = table.find(name);
    return it == table.end() ? fail("unknown tool: " + name) : (this->*it->second)(args);
}

QJsonObject McpServer::tool_bk_load(const QJsonObject& args) {
    if (!romsOk_) return fail("ROMs not loaded from " + QString::fromStdString(romDir_));
    // С AZБК — в уже работающую систему (загрузите ДОС с AZ0 и дождитесь её), как файл с
    // диска: без сброса, без смены машины и подъёма монитора.
    if (board_.azbk()) {
        if (args.contains("machine") || args.value("reset").toBool(false))
            return fail("AZБК установлен: machine и reset не применяются — .BIN кладётся в работающую систему");
        uint16_t a = 0, l = 0;
        const bool run = args.value("run").toBool(true);
        if (!board_.loadBin(args.value("path").toString().toStdString(), run, &a, &l))
            return fail("cannot load " + args.value("path").toString());
        lastBin_ = args.value("path").toString();
        const uint16_t entry = board_.cpu().pc();
        RunOutcome r;
        const int frames = args.value("frames").toInt(0);
        if (frames > 0) r = runFrames(frames);
        return textContent(QString("AZБК: %1 положен в работающую систему: addr=%2 len=%3 (octal)%4.%5\n%6")
            .arg(lastBin_).arg(oct6(a)).arg(oct6(l))
            .arg(run ? QString(", пуск с %1, SP=001000").arg(oct6(entry)) : QString())
            .arg(frames > 0 ? "\n" + runText(r) : QString())
            .arg(regsText()));
    }
    // Машину выбирает программа (запись в 0177662 или вызовы БОС — БК-0011М) только при
    // выборе auto; явно выбранная машина (аргумент machine или выбор сервера) не меняется.
    const QString path = args.value("path").toString();
    bk::MachineChoice choice = choice_;
    if (args.contains("machine")
        && !bk::Board::parseMachineChoice(args.value("machine").toString().toStdString(), choice))
        return fail("machine must be \"auto\", \"bk10\", \"bk10f\" or \"bk11m\"");
    const bk::Machine wantM = bk::Board::machineFor(choice, path.toStdString());
    const bool want11 = wantM == bk::Machine::Bk0011m;
    QString switched;
    if (switchMachine(wantM))
        switched = QString("Машина переключена на %1%2. ")
            .arg(QString::fromUtf8(bk::Board::machineName(board_.machine())))
            .arg(choice != bk::MachineChoice::Auto ? QString() : want11
                 ? QString(" (программа для неё: палитра 0177662 или вызовы БОС)")
                 : QString(" (программа для неё)"));
    if (args.value("reset").toBool(false)) {
        board_.reset();          // заодно сбрасывает трассу: данные двух игр не смешиваются
        cyrState_ = false;
    }
    board_.ensureMonitorBooted();
    uint16_t a = 0, l = 0;
    bool run = args.value("run").toBool(true);
    if (!board_.loadBin(args.value("path").toString().toStdString(), run, &a, &l))
        return fail("cannot load " + args.value("path").toString());
    lastBin_ = args.value("path").toString();
    const uint16_t pc = board_.cpu().pc();
    QString entry;
    if (run) {
        entry = QString(" Точка входа %1").arg(oct6(pc));
        // Для образов ниже 01000 точка входа выбирается эвристикой автостарта
        // (заполнение стека) и может не совпадать с адресом загрузки.
        entry += (pc == a) ? QString(".") : QString(" (автостарт; адрес загрузки %1).").arg(oct6(a));
    }
    RunOutcome r;
    const int frames = args.value("frames").toInt(0);
    if (frames > 0) r = runFrames(frames);
    return textContent(switched + QString("Loaded %1: addr=%2 len=%3 (octal).%4%5\n%6")
        .arg(lastBin_).arg(oct6(a)).arg(oct6(l)).arg(entry)
        .arg(frames > 0 ? "\n" + runText(r) : QString())
        .arg(regsText()));
}

QJsonObject McpServer::tool_bk_fdd_wlog(const QJsonObject& args) {
    auto& fdd = board_.kngmd().fdd();
    const QString path = args.value("path").toString();
    if (path.isEmpty()) return fail("path required");
    FILE* f = std::fopen(path.toStdString().c_str(), "w");
    if (!f) return fail("cannot open " + path);
    for (const auto& e : fdd.writeLog())
        std::fprintf(f, "%c %06o %u %u %u %06o\n", e.kind == bk::Fdd::LogEntry::Kind::Marker ? 'M'
                     : 'W',
                     e.value, e.track, e.side, e.head, e.pc);
    std::fclose(f);
    const size_t n = fdd.writeLog().size();
    if (args.value("clear").toBool()) fdd.clearWriteLog();
    return textContent(QString("%1 written words dumped to %2").arg(n).arg(path));
}

QJsonObject McpServer::tool_bk_disk_save(const QJsonObject& args) {
    const int drive = args.value("drive").toInt(0);
    auto& fdd = board_.kngmd().fdd();
    if (!fdd.attached(drive)) return fail("no disk in drive " + QString::number(drive));
    const bool dirty = fdd.dirty(drive);
    const QString path = args.value("path").toString();
    const bool ok = path.isEmpty() ? fdd.save(drive) : fdd.saveAs(drive, path.toStdString());
    if (!ok) return fail("cannot write image");
    return textContent(QString("Disk %1 written to %2 (%3).").arg(drive)
        .arg(path.isEmpty() ? QString::fromStdString(fdd.path(drive)) : path)
        .arg(dirty ? "had changes" : "no changes since attach"));
}

QJsonObject McpServer::tool_bk_machine(const QJsonObject& args) {
    QString head;
    if (args.contains("machine")) {
        bk::MachineChoice c;
        if (!bk::Board::parseMachineChoice(args.value("machine").toString().toStdString(), c))
            return fail("machine must be \"auto\", \"bk10\", \"bk10f\" or \"bk11m\"");
        choice_ = c;
        if (c == bk::MachineChoice::Auto) {
            // Авто: машину выбирает загруженная программа; нет её — машину выберет следующая.
            const QString bin = lastBin_;
            const bk::Machine m = bk::Board::machineFor(c, bin.toStdString());
            if (bin.isEmpty()) {
                head = "Выбор машины: auto — её выберет следующая программа (bk_load).";
            } else if (m != board_.machine()) {
                switchMachine(m);
                board_.ensureMonitorBooted();
                if (board_.loadBin(bin.toStdString(), true)) lastBin_ = bin;
                head = QString("Выбор машины: auto. Программа %1 — для %2: машина переключена, программа "
                               "загружена заново.").arg(bin, QString::fromUtf8(bk::Board::machineName(m)));
            } else {
                head = QString("Выбор машины: auto. Программа %1 подходит этой машине.").arg(lastBin_);
            }
        } else if (switchMachine(bk::Board::machineFor(c))) {
            head = "Машина переключена, питание включено заново.";
            if (board_.diskAttached(0) && !board_.bk11()) {
                // БК-0010: сначала монитор, потом автозагрузчик контроллера (на 11М это делает БОС).
                board_.ensureMonitorBooted();
                board_.bootFromDisk();
                head += " Загрузка с дискеты A.";
            }
        } else {
            head = "Машина уже такая — ничего не меняю (выбор теперь явный, программа его не меняет).";
        }
    }
    if (args.contains("ay")) board_.setAy(args.value("ay").toBool());
    if (args.contains("ay2")) board_.setAy2(args.value("ay2").toBool());
    if (args.contains("covox")) board_.setCovox(args.value("covox").toBool());
    if (args.contains("menestrel")) board_.setMenestrel(args.value("menestrel").toBool());
    if (args.contains("menestrel5")) board_.setMenestrelFive(args.value("menestrel5").toBool());
    RunOutcome r;
    const int frames = args.value("frames").toInt(0);
    if (frames > 0) r = runFrames(frames);
    return textContent((head.isEmpty() ? QString() : head + "\n") + machineText() + "\n"
                       + (frames > 0 ? runText(r) + "\n" : QString()) + regsText());
}

QJsonObject McpServer::tool_bk_reset(const QJsonObject& args) {
    if (args.contains("machine")) {
        bk::MachineChoice c;
        if (!bk::Board::parseMachineChoice(args.value("machine").toString().toStdString(), c))
            return fail("machine must be \"auto\", \"bk10\", \"bk10f\" or \"bk11m\"");
        choice_ = c;                                    // auto — машина остаётся, её выберет bk_load
        if (c != bk::MachineChoice::Auto) switchMachine(bk::Board::machineFor(c));
    }
    if (args.contains("ay")) board_.setAy(args.value("ay").toBool());
    if (args.contains("ay2")) board_.setAy2(args.value("ay2").toBool());
    if (args.contains("covox")) board_.setCovox(args.value("covox").toBool());
    if (args.contains("menestrel")) board_.setMenestrel(args.value("menestrel").toBool());
    if (args.contains("menestrel5")) board_.setMenestrelFive(args.value("menestrel5").toBool());
    if (args.contains("cpu_phase")) board_.setCpuPhase(args.value("cpu_phase").toInt());
    if (args.contains("smk")) {
        // Повторное включение — как установка платы в выключенную машину: ДОЗУ с нуля
        board_.setSmk512(false);
        board_.setSmk512(args.value("smk").toBool());
    }
    // AZБК: карта SD, диск AZ0 (с AZ и `disk` — тоже он), запись, доработка 037. Смена карты,
    // записи или 037 при стоящей плате — переустановка (память платы с нуля), смена одного
    // AZ0 — замена образа на ходу. Негодная карта — отказ, и ничего не меняется.
    bk::Azbk::Config cfg = azCfg_;
    bool cfgChanged = false;
    if (args.contains("az_sd")) {
        const QString d = args.value("az_sd").toString();
        cfg.sdDir = (d.isEmpty() ? QString::fromStdString(romDir_) + "/azbk" : d).toStdString();
        cfgChanged = true;
    }
    const bool azWanted = args.contains("az") ? args.value("az").toBool() : board_.azbk();
    QString unit0;
    bool unit0Given = args.contains("az_unit0");
    if (unit0Given) unit0 = args.value("az_unit0").toString();
    else if (azWanted && args.contains("disk")) { unit0 = args.value("disk").toString(); unit0Given = true; }
    if (unit0Given) {
        if (unit0.isEmpty()) cfg.units.erase(0); else cfg.units[0] = unit0.toStdString();
    }
    // disk_rw с AZ — образ AZ0 на запись в свой файл (иначе записи БК — в памяти поверх него).
    const bool unit0RwGiven = azWanted && args.contains("disk_rw");
    if (unit0RwGiven) { if (args.value("disk_rw").toBool()) cfg.rwUnits.insert(0); else cfg.rwUnits.erase(0); }
    if (args.contains("az_rw")) { cfg.rw = args.value("az_rw").toBool(); cfgChanged = true; }
    if (args.contains("az_037")) { cfg.mod037 = args.value("az_037").toBool(); cfgChanged = true; }
    if (args.contains("az_nomon")) { cfg.noMon = args.value("az_nomon").toBool(); cfgChanged = true; }
    cfg.writeDir = azWriteDirFor(QString::fromStdString(cfg.sdDir), cfg.rw).toStdString();
    if (azWanted && (cfgChanged || unit0Given || !board_.azbk())) {
        std::string err;
        if (!bk::Azbk::usable(cfg, &err)) return fail("AZБК: " + QString::fromStdString(err));
        if (board_.azbk() && !cfgChanged) {
            board_.az().setUnitRw(0, cfg.rwUnits.count(0) != 0);
            board_.setAzUnit(0, unit0.toStdString());
        }
        else if (!board_.setAzbk(true, cfg, &err)) return fail("AZБК: " + QString::fromStdString(err));
    } else if (!azWanted && board_.azbk()) {
        board_.setAzbk(false);
    } else if (unit0RwGiven) {
        board_.az().setUnitRw(0, cfg.rwUnits.count(0) != 0);
    }
    azCfg_ = cfg;
    QString netNote;
    if (args.contains("az_net")) {
        // Кабель вставляют на ходу: плата не переустанавливается.
        azCfg_.net = args.value("az_net").toString().toStdString();
        if (board_.azbk() && !board_.az().setNet(azCfg_.net))
            return fail("AZБК: сеть: " + QString::fromStdString(board_.az().ctrl().netStatus()));
        if (board_.azbk() && !board_.az().ctrl().netStatus().empty())
            netNote = " Сеть: " + QString::fromStdString(board_.az().ctrl().netStatus()) + ".";
    }
    if (args.contains("az_vga")) board_.setAzVga(args.value("az_vga").toBool());
    board_.reset();
    cyrState_ = false;
    lastBin_.clear();
    QString extra;
    if (args.contains("disk") && !board_.azbk()) {
        const QString path = args.value("disk").toString();
        board_.detachDisk(0);
        if (!path.isEmpty()) {
            board_.ensureMonitorBooted();
            if (!board_.attachDisk(0, path.toStdString(), !args.value("disk_rw").toBool(false)))
                return fail("cannot attach disk " + path);
            board_.kngmd().fdd().setLog(true);
            board_.bootFromDisk();
            extra = QString(" Disk %1, booting.").arg(path);
        } else {
            extra = " Disk ejected.";
        }
    }
    if (args.contains("hdd_ctl")) {
        bk::Board::HddController c;
        if (!bk::Board::parseHddController(args.value("hdd_ctl").toString().toStdString(), c))
            return fail("hdd_ctl: expected auto, smk or samara");
        board_.setHddController(c);
    }
    if (args.contains("hdd") && board_.azbk()) return fail("hdd: с контроллером AZБК винчестеры СМК и «Самары» не подключаются");
    if (args.contains("hdd")) {
        const QString path = args.value("hdd").toString();
        board_.detachHdd(0);
        if (!path.isEmpty()) {
            // Винчестер СМК — узел платы; «Самаре» плата не нужна.
            if (board_.resolveHddController(path.toStdString()) == bk::Board::HddController::Smk
                && !board_.smk512())
                board_.setSmk512(true);
            std::string err;
            if (!board_.attachHdd(0, path.toStdString(), !args.value("hdd_rw").toBool(false), &err))
                return fail("cannot attach HDD " + path + ": " + QString::fromStdString(err));
            board_.bootFromHdd();
            const bk::HddDrive& d = board_.ide().drive(0);
            extra += QString(" HDD %1 (C/H/S %2/%3/%4) on %5, booting.").arg(path)
                         .arg(d.cylinders()).arg(d.heads()).arg(d.sectors())
                         .arg(board_.hddSamara() ? "«Самара»" : "СМК-512");
        } else {
            board_.reset();
            extra += " HDD detached.";
        }
    }
    if (board_.smk512()) extra += " СМК-512 on.";
    if (board_.azbk()) {
        extra += " AZБК on (SD " + QString::fromStdString(board_.az().config().sdDir) + ")";
        for (const auto& u : board_.az().ctrl().units())
            extra += QString(", AZ%1=%2").arg(u.unit).arg(QString::fromStdString(u.host.empty() ? u.name : u.host));
        const bk::EthPort* port = board_.az().ctrl().net().port();
        extra += port ? ", network " + QString::fromStdString(port->describe()) : QString(", network unplugged");
        extra += "." + netNote;
    }
    extra = QString(" %1%2.").arg(QString::fromUtf8(bk::Board::machineName(board_.machine())))
                .arg(board_.ay() ? ", AY on" : "") + extra;
    RunOutcome r;
    const int frames = args.value("frames").toInt(0);
    if (frames > 0) r = runFrames(frames);
    return textContent(QString("Reset (CPU phase %1).%2\n").arg(board_.cpuPhase()).arg(extra)
                       + (frames > 0 ? runText(r) + "\n" : QString()) + regsText());
}

QJsonObject McpServer::tool_bk_run(const QJsonObject& args) {
    const int maxFrames = args.value("max_frames").toInt(200);
    std::vector<InputStep> script;
    QString err;
    if (args.contains("input") && !parseInputScript(args.value("input").toArray(), script, err))
        return fail(err);
    // Время хоста: сколько занял прогон и самый долгий кадр. live_vga — рисовать кадр
    // AZБК построчно, как в окне GUI (иначе он рисуется только по запросу).
    const bool liveWas = board_.azLive();
    if (args.contains("live_vga")) board_.setAzLive(args.value("live_vga").toBool());
    QElapsedTimer total, frame;
    qint64 worst = 0;
    int worstAt = -1, n = 0;
    total.start(); frame.start();
    const RunOutcome r = runFrames(maxFrames, script, [&] {
        const qint64 ns = frame.nsecsElapsed();
        if (ns > worst) { worst = ns; worstAt = n; }
        ++n;
        frame.restart();
    });
    const double hostMs = total.nsecsElapsed() / 1e6;
    board_.setAzLive(liveWas);
    const double realMs = r.frames * 1000.0 * board_.ticksPerFrame() / board_.cpuFreqHz();
    const QString host = r.frames > 0
        ? QString("\nHost: %1 ms for %2 ms of BK time (%3x real time); slowest frame %4 ms (#%5)%6.")
              .arg(hostMs, 0, 'f', 1).arg(realMs, 0, 'f', 1).arg(realMs / std::max(hostMs, 1e-3), 0, 'f', 2)
              .arg(worst / 1e6, 0, 'f', 2).arg(worstAt)
              .arg(board_.azbk() ? (board_.azLive() || args.value("live_vga").toBool() ? ", VGA drawn per line" : ", VGA on demand") : "")
        : QString();
    return textContent(QString("%1%4\n%2\n%3")
        .arg(runText(r)).arg(regsText()).arg(disasmText(board_.cpu().pc(), 3)).arg(host));
}

QJsonObject McpServer::tool_bk_run_until(const QJsonObject& args) {
    uint16_t target; QString err;
    if (!resolveAddr(args, "addr", target, err)) return fail(err);
    int maxTicks = args.value("max_ticks").toInt(bk::Board::kDebugRunTicks);
    bool hit = board_.runUntil(target, maxTicks);
    board_.clearBreakHit();
    return textContent(QString("%1 target %2.\n%3")
        .arg(hit ? "Reached" : "Did NOT reach").arg(oct6(target)).arg(regsText()));
}

QJsonObject McpServer::tool_bk_step(const QJsonObject& args) {
    int cnt = args.value("count").toInt(1);
    for (int i = 0; i < cnt && !board_.cpu().halted(); ++i) board_.stepInstruction();
    return textContent(regsText() + "\n" + disasmText(board_.cpu().pc(), 3));
}

QJsonObject McpServer::tool_bk_step_over(const QJsonObject&) {
    board_.stepOver();
    return textContent(regsText() + "\n" + disasmText(board_.cpu().pc(), 3));
}

QJsonObject McpServer::tool_bk_regs(const QJsonObject&) {
    return textContent(regsText());
}

QJsonObject McpServer::tool_bk_set_reg(const QJsonObject& args) {
    QString rn = args.value("name").toString().toUpper();
    long val; if (!parseNumber(args.value("value"), val)) return fail("bad value");
    uint16_t v = val & 0xFFFF;
    auto& c = board_.cpu();
    if (rn == "PSW") c.psw = v;
    else if (rn == "SP") c.r[6] = v;
    else if (rn == "PC") c.r[7] = v;
    else if (rn.size() == 2 && rn[0] == 'R' && rn[1] >= '0' && rn[1] <= '7') c.r[rn[1].digitValue()] = v;
    else return fail("unknown register " + rn);
    return textContent(regsText());
}

QJsonObject McpServer::tool_bk_read_mem(const QJsonObject& args) {
    if (args.contains("az_addr")) {
        // Физическая память AZБК: байтовый адрес в 32 Мбайт.
        if (!board_.azbk()) return fail("AZБК не установлен");
        long base;
        if (!parseNumber(args.value("az_addr"), base) || base < 0 || base >= long(bk::Azbk::MEM_BYTES))
            return fail("az_addr: байтовый адрес 0..0177777777");
        const int len = args.value("len").toInt(32);
        QString out;
        for (int i = 0; i < (len + 1) / 2; i += 8) {
            const uint32_t at = static_cast<uint32_t>(base) + uint32_t(i) * 2;
            QString line = QString("%1 (стр %2):").arg(at, 9, 8, QChar('0')).arg(at >> 12, 5, 8, QChar('0'));
            for (int j = 0; j < 8 && i + j < (len + 1) / 2; ++j) line += " " + oct6(board_.az().memWord(at + uint32_t(j) * 2));
            out += line + "\n";
        }
        return textContent(out);
    }
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    int len = args.value("len").toInt(32);
    bool bytes = args.value("format").toString() == "bytes";
    QString out;
    if (bytes) {
        for (int i = 0; i < len; i += 16) {
            QString line = oct6((uint16_t)(a + i)) + ":";
            for (int j = 0; j < 16 && i + j < len; ++j)
                line += QString::asprintf(" %03o", board_.memory().peekByte((uint16_t)(a + i + j)));
            out += line + "\n";
        }
    } else {
        int words = (len + 1) / 2;
        for (int i = 0; i < words; i += 8) {
            QString line = oct6((uint16_t)(a + i * 2)) + ":";
            for (int j = 0; j < 8 && i + j < words; ++j)
                line += " " + oct6(board_.memory().peekWord((uint16_t)(a + (i + j) * 2)));
            out += line + "\n";
        }
    }
    return textContent(out);
}

QJsonObject McpServer::tool_bk_write_mem(const QJsonObject& args) {
    if (args.contains("az_addr")) {
        if (!board_.azbk()) return fail("AZБК не установлен");
        long base;
        if (!parseNumber(args.value("az_addr"), base) || base < 0 || base >= long(bk::Azbk::MEM_BYTES))
            return fail("az_addr: байтовый адрес 0..0177777777");
        std::vector<long> vals;
        for (const auto& v : args.value("words").toArray()) {
            long x;
            if (!parseNumber(v, x)) return fail("bad word value — nothing written");
            vals.push_back(x);
        }
        for (size_t i = 0; i < vals.size(); ++i)
            board_.az().setMemWord(static_cast<uint32_t>(base) + uint32_t(i) * 2, static_cast<uint16_t>(vals[i]));
        return textContent(QString("Wrote %1 words into AZ memory at %2.").arg(vals.size()).arg(base, 0, 8));
    }
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    // Страницу В-В пишем ЧЕРЕЗ ШИНУ, чтобы устройство увидело запись (иначе
    // правка 0177712 не перезапустила бы таймер, а 0177664 — не сдвинула экран).
    // Обычную память — poke, минуя защиту ПЗУ: отладчику нужно уметь пропатчить
    // и постоянную память. Явный флаг bus перекрывает это правило.
    const bool viaBus = args.contains("bus") ? args.value("bus").toBool()
                                             : (a >= bk::ADDR_IO_PAGE);
    // Сначала разобрать все значения: при ошибке память не трогаем вовсе.
    const bool asWords = args.contains("words");
    std::vector<long> vals;
    for (const auto& v : args.value(asWords ? "words" : "bytes").toArray()) {
        long x;
        if (!parseNumber(v, x)) return fail(QString("bad value #%1 '%2' — nothing written")
                                                .arg(vals.size()).arg(v.toVariant().toString()));
        vals.push_back(x);
    }
    int n = 0;
    if (asWords) {
        for (long x : vals) {
            const uint16_t ad = (uint16_t)(a + n * 2), val = (uint16_t)(x & 0xFFFF);
            if (viaBus) board_.memory().writeWord(ad, val); else board_.memory().pokeWord(ad, val);
            ++n;
        }
        return textContent(QString("Wrote %1 words at %2 (%3).").arg(n).arg(oct6(a))
                               .arg(viaBus ? "через шину" : "напрямую в память"));
    }
    if (args.contains("bytes")) {
        for (long x : vals) {
            const uint16_t ad = (uint16_t)(a + n);
            if (viaBus) board_.memory().writeByte(ad, (uint8_t)(x & 0xFF));
            else        board_.memory().pokeByte(ad, (uint8_t)(x & 0xFF));
            ++n;
        }
        return textContent(QString("Wrote %1 bytes at %2 (%3).").arg(n).arg(oct6(a))
                               .arg(viaBus ? "через шину" : "напрямую в память"));
    }
    return fail("provide 'words' or 'bytes'");
}

QJsonObject McpServer::tool_bk_disasm(const QJsonObject& args) {
    uint16_t a = board_.cpu().pc(); QString err;
    if (args.contains("addr")) { if (!resolveAddr(args, "addr", a, err)) return fail(err); }
    return textContent(disasmText(a, args.value("count").toInt(16)));
}

QJsonObject McpServer::tool_bk_break(const QJsonObject& args) {
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    board_.addBreakpoint(a);
    QString when = args.value("when").toString().trimmed();
    if (!when.isEmpty()) {
        using Cond = bk::Board::BreakCond;
        Cond c{};
        static const char* ops[] = {">=", "<=", "==", "!=", ">", "<"};
        static const Cond::Op opc[] = {Cond::Op::Ge, Cond::Op::Le, Cond::Op::Eq,
                                       Cond::Op::Ne, Cond::Op::Gt, Cond::Op::Lt};
        int oi = -1, pos = -1;
        for (int k = 0; k < 6; ++k) { int p = when.indexOf(ops[k]); if (p >= 0) { oi = k; pos = p; break; } }
        if (oi < 0) return fail("condition needs one of == != < > >= <=");
        c.op = opc[oi];
        QString lhs = when.left(pos).trimmed();
        QString rhs = when.mid(pos + (int)QString(ops[oi]).size()).trimmed();
        long val; if (!parseNumber(QJsonValue(rhs), val)) return fail("bad value in condition");
        c.val = (uint16_t)(val & 0xFFFF);
        if (lhs.size() == 2 && (lhs[0] == 'R' || lhs[0] == 'r') && lhs[1] >= '0' && lhs[1] <= '7') {
            c.lhs = Cond::Lhs::Reg; c.a = lhs[1].digitValue();
        } else if (lhs.startsWith('@')) {
            bool byte = lhs.endsWith(".b");
            QString as = lhs.mid(1, lhs.size() - 1 - (byte ? 2 : 0)).trimmed();
            c.lhs = byte ? Cond::Lhs::Byte : Cond::Lhs::Word;
            long n;
            if (parseNumber(QJsonValue(as), n)) c.a = (uint16_t)(n & 0xFFFF);
            else { uint16_t sa; if (!symAddrOf(as.toStdString(), sa)) return fail("bad address in condition"); c.a = sa; }
        } else return fail("condition LHS must be Rn or @addr");
        board_.setBreakCond(a, c);
    }
    return textContent(QString("Breakpoint set at %1%2.").arg(oct6(a))
        .arg(when.isEmpty() ? QString() : QString(" when %1").arg(when)));
}

QJsonObject McpServer::tool_bk_unbreak(const QJsonObject& args) {
    if (args.value("all").toBool(false)) {
        for (uint16_t bp : std::vector<uint16_t>(board_.breakpoints().begin(), board_.breakpoints().end()))
            board_.removeBreakpoint(bp);
        return textContent("All breakpoints removed.");
    }
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    board_.removeBreakpoint(a);
    return textContent(QString("Breakpoint at %1 removed.").arg(oct6(a)));
}

QJsonObject McpServer::tool_bk_breakpoints(const QJsonObject&) {
    QString out = "Breakpoints:";
    if (board_.breakpoints().empty()) out += " (none)";
    for (uint16_t bp : board_.breakpoints()) {
        out += " " + oct6(bp);
        const std::string* it = symAt(bp); if (it) out += QString("<%1>").arg(QString::fromStdString(*it));
    }
    return textContent(out);
}

QJsonObject McpServer::tool_bk_key(const QJsonObject& args) {
    // Защёлкнуть код в 0177662 и выставить «клавиша физически нажата»
    // (0177716, бит 6, активный низкий). Игры, опрашивающие этот бит (Digger,
    // PITON), реагируют только пока клавиша удерживается — поэтому frames>0
    // (нажать / прогнать / отпустить) или hold=true + отдельный bk_run.
    // «СТОП» — не код КОИ-7: клавиша вынесена из матрицы и вызывает
    // внеприоритетное прерывание по вектору 4. Обрабатываем отдельно.
    {
        const std::string kn = bk::normName(args.value("key").toString().toStdString());
        if (kn == "stop" || kn == "стоп") {
            board_.pressStop();
            const int fr = args.value("frames").toInt(0);
            QString tail;
            if (fr > 0) tail = "\n" + runText(runFrames(fr)) + "\n" + regsText();
            return textContent("Клавиша СТОП: внеприоритетное прерывание по вектору 4." + tail);
        }
    }
    std::vector<uint16_t> codes;
    bool present = false;
    QString warn, err;
    if (!resolveKey(args, codes, present, warn, err)) return fail(err);
    const bool hold = args.value("hold").toBool(false);
    const int frames = args.value("frames").toInt(0);
    const int relFrames = args.value("release_frames").toInt(0);

    QString pre;
    if (present && codes.size() > 1) {
        // Префикс РУС/ЛАТ: регистр кода хранит один код, между ними нужен кадр.
        for (size_t i = 0; i + 1 < codes.size(); ++i) {
            board_.pressKey(codes[i]);
            board_.setKeyHeld(true);
            runFrames(1);
            board_.setKeyHeld(false);
        }
        pre = QString(" (с префиксом %1)").arg(oct6(codes.front()));
    }
    const uint16_t code = present ? codes.back() : 0;
    if (present) board_.pressKey(code);

    QString msg, tail;
    if (frames > 0) {
        board_.setKeyHeld(true);
        const RunOutcome r = runFrames(frames);
        tail = "\n" + runText(r);
        if (!hold) {
            board_.setKeyHeld(false);
            if (relFrames > 0) tail += "\n" + runText(runFrames(relFrames));
        }
        msg = present
            ? QString("Клавиша %1%2%3 удержана %4 кадр(ов)%5.")
                  .arg(oct6(code)).arg(keyLabel(code)).arg(pre).arg(frames)
                  .arg(hold ? ", осталась нажатой" : " и отпущена")
            : QString("Прогнано %1 кадр(ов) без нажатия.").arg(frames);
        tail += "\n" + regsText();
    } else {
        board_.setKeyHeld(hold);
        msg = present
            ? QString("Клавиша %1%2%3 %4.").arg(oct6(code)).arg(keyLabel(code)).arg(pre)
                  .arg(hold ? "нажата и удерживается" : "нажата (тап)")
            : (hold ? QString("Клавиша удерживается.") : QString("Клавиша отпущена."));
    }
    return textContent(msg + warn + tail);
}

QJsonObject McpServer::tool_bk_joystick(const QJsonObject& args) {
    // Джойстик на параллельном порту 0177714 (нажато = 1). Раскладка липкая:
    // задал один раз — действует на все последующие вызовы и на bk_io_state.
    if (args.contains("layout")) {
        bk::JoyStandard s;
        if (!bk::joyParseStandard(args.value("layout").toString().toStdString(), s))
            return fail("неизвестная раскладка '" + args.value("layout").toString() +
                        "' (standard | breakhouse | swcorp | klad2)");
        joyStd_ = s;
    }
    uint16_t v = 0;
    bool present = false;
    QString err;
    if (!resolveJoy(args, v, present, err)) return fail(err);
    if (present) board_.setJoystick(v);
    else v = board_.joystick();

    const int frames = args.value("frames").toInt(0);
    const bool hold = args.value("hold").toBool(false);
    QString tail;
    if (frames > 0) {
        const RunOutcome r = runFrames(frames);
        tail = "\n" + runText(r);
        if (!hold) { board_.setJoystick(0); tail += "\n0177714 сброшен в 000000."; }
        tail += "\n" + regsText();
    }
    return textContent(QString("0177714 = %1 [%2]  раскладка=%3 (%4)%5")
        .arg(oct6(v)).arg(QString::fromStdString(bk::joyDecode(joyStd_, v)))
        .arg(bk::joyStandardName(joyStd_)).arg(QString::fromUtf8(bk::joyStandardTitle(joyStd_)))
        .arg(tail));
}

QJsonObject McpServer::tool_bk_screenshot(const QJsonObject& args) {
    if (args.value("frames").toInt(0) > 0) runFrames(args.value("frames").toInt(0));
    // В построчном режиме кадр уже нарисован лучом (с палитрами по ходу кадра);
    // перерисовка целиком стёрла бы эти эффекты — только для смены цвет/моно.
    const bool mono = args.value("mono").toBool(false);
    if (!board_.scanlineRender() || mono == board_.screen().colorMode()) {
        board_.screen().setColorMode(!mono);
        board_.screen().render(board_.memory());
    }
    // С AZБК — его VGA 1024x768, если не попросили экран самой БК (tv).
    const bool vga = board_.azbk() && board_.azVga() && !args.value("tv").toBool(false);
    const uint32_t* px = vga ? board_.displayFrame().px
                       : args.value("raw").toBool(false) ? board_.screen().pixels() : board_.screenFrame().px;
    const int w = vga ? bk::Azbk::VGA_W : bk::Screen::TEX_W, h = vga ? bk::Azbk::VGA_H : bk::Screen::TEX_H;
    QImage img = QImage(reinterpret_cast<const uchar*>(px), w, h, QImage::Format_ARGB32).copy();
    QString path = args.value("path").toString(), note = vga ? "AZБК VGA 1024x768" : "BK screen";
    if (!path.isEmpty()) { if (!img.save(path)) return fail("cannot write " + path); note += " (also written to " + path + ")"; }
    QByteArray png; QBuffer buf(&png); buf.open(QIODevice::WriteOnly); img.save(&buf, "PNG"); buf.close();
    QJsonObject txt{{"type", "text"}, {"text", note}};
    QJsonObject im{{"type", "image"}, {"data", QString::fromLatin1(png.toBase64())}, {"mimeType", "image/png"}};
    return QJsonObject{{"content", QJsonArray{txt, im}}, {"isError", false}};
}

QJsonObject McpServer::tool_bk_step_out(const QJsonObject& args) {
    using SO = bk::Board::StepOut;
    const SO r = board_.stepOut(args.value("max_ticks").toInt(bk::Board::kDebugRunTicks));
    QString what = r == SO::Returned ? "Returned to caller."
                 : r == SO::Halt     ? "CPU halted before returning."
                 : r == SO::Break    ? (board_.watchHit() ? "Stopped on a watchpoint." : "Stopped on a breakpoint.")
                                     : "Did not return within the tick limit.";
    board_.clearBreakHit();
    return textContent(what + "\n" + regsText() + "\n" + disasmText(board_.cpu().pc(), 3));
}

QJsonObject McpServer::tool_bk_audio(const QJsonObject& args) {
    // Прогнать кадры, захватывая выход пьезодинамика (0177716, бит 6) как PCM.
    // Отдаём: разбор (пик/RMS/огибающая/тоны), опционально WAV-файл и — если
    // клиент говорит на протоколе 2025-03-26 и новее — inline-блок type:"audio".
    const QString path = args.value("path").toString();
    const bool doRun = args.value("run").toBool(true);
    long frames = 100;
    if (args.contains("frames")) parseNumber(args.value("frames"), frames);
    if (frames < 1) frames = 1;
    const int rate = 44100;
    uint64_t tick0 = board_.totalTicks();

    board_.sound().setEnabled(true);
    std::vector<int16_t> samples;           // стерео: L, R чередуются
    int16_t tmp[2 * 4096];
    auto drain = [&]() {
        size_t got;
        while ((got = board_.sound().read(tmp, 4096)) > 0)
            samples.insert(samples.end(), tmp, tmp + 2 * got);
    };
    RunOutcome r;
    if (doRun) {
        board_.sound().clear();            // отбросить накопленное до захвата
        board_.setSpeakerLog(true);
        board_.clearSpeakerLog();
        std::vector<InputStep> script;
        QString err;
        if (args.contains("input") && !parseInputScript(args.value("input").toArray(), script, err))
            return fail(err);
        // FIFO динамика сливаем после каждого кадра: он ограничен четвертью
        // секунды и иначе терял бы начало записи.
        r = runFrames((int)frames, script, drain);
    } else {
        drain();                            // просто забрать то, что уже в FIFO
        r.reason = "no-run";
        // Буфер — это ПРОШЛОЕ: отматываем начало окна назад на его длительность,
        // иначе разбор на тоны искал бы фронты в ещё не наступивших тактах.
        const uint64_t span = (uint64_t)(samples.size() / 2 * double(board_.cpuFreqHz()) / rate);
        tick0 = (tick0 > span) ? tick0 - span : 0;
    }

    if (!path.isEmpty() && !writeWav(path, samples, rate))
        return fail("cannot write " + path);

    // --- анализ: пик, RMS (всего и по каналам), доля «не тишины», длительность
    const size_t nfr = samples.size() / 2;
    int peak = 0;
    long active = 0;
    double sumsq = 0, sumL = 0, sumR = 0;
    for (size_t i = 0; i < nfr; ++i) {
        const int16_t l = samples[2 * i], rr = samples[2 * i + 1];
        peak = std::max({peak, std::abs(int(l)), std::abs(int(rr))});
        if (std::abs(int(l)) > 400 || std::abs(int(rr)) > 400) ++active;
        sumL += double(l) * l;
        sumR += double(rr) * rr;
    }
    sumsq = sumL + sumR;
    const double ms = nfr * 1000.0 / rate;
    const int rms = nfr ? (int)std::sqrt(sumsq / (2.0 * nfr)) : 0;
    const int rmsL = nfr ? (int)std::sqrt(sumL / nfr) : 0, rmsR = nfr ? (int)std::sqrt(sumR / nfr) : 0;

    QString out = QString("Захвачено %1 стерео-сэмплов (%2 мс, 44100 Гц стерео)%3\n"
                          "пик=%4/32767  RMS=%5 (левый %8, правый %9)  не тишина=%6%7")
        .arg(nfr).arg(ms, 0, 'f', 0)
        .arg(path.isEmpty() ? QString() : QString(", записано в " + path))
        .arg(peak).arg(rms)
        .arg(QString::number(nfr ? active * 100 / (long)nfr : 0) + "%")
        .arg(doRun ? "\n" + runText(r) : QString())
        .arg(rmsL).arg(rmsR);

    // --- огибающая: RMS по окнам, ASCII-«спарклайн»
    if (nfr) {
        const int cols = std::min<int>(72, std::max<int>(1, (int)nfr / 64));
        const char* ramp = " .:-=+*#%@";
        QString spark[2];
        for (int ch = 0; ch < 2; ++ch)
            for (int c = 0; c < cols; ++c) {
                const size_t a = nfr * c / cols, b = nfr * (c + 1) / cols;
                double s = 0;
                for (size_t i = a; i < b; ++i) s += double(samples[2 * i + ch]) * samples[2 * i + ch];
                const int lv = (b > a) ? (int)std::sqrt(s / (b - a)) : 0;
                spark[ch] += ramp[std::clamp(lv * 9 / 12000, 0, 9)];
            }
        out += QString("\nогибающая (RMS, 0..%1 мс):\nL %2\nR %3\n").arg(ms, 0, 'f', 0).arg(spark[0], spark[1]);
    }

    // --- тоны: по фронтам динамика (точнее, чем нулевые пересечения PCM)
    out += "\n" + toneReport(tick0);

    // --- сырые сэмплы окном (по запросу)
    if (args.contains("raw_ms") || args.contains("raw_start_ms")) {
        const int startMs = args.value("raw_start_ms").toInt(0);
        const int lenMs = std::clamp(args.value("raw_ms").toInt(5), 1, 200);
        const size_t a = std::min(nfr, (size_t)(startMs * rate / 1000));
        const size_t b = std::min(nfr, a + (size_t)(lenMs * rate / 1000));
        out += QString("\nсырые сэмплы int16 L/R [%1..%2 мс], %3 шт:\n").arg(startMs).arg(startMs + lenMs).arg(b - a);
        for (size_t i = a; i < b; ++i)
            out += QString("%1/%2").arg(samples[2 * i]).arg(samples[2 * i + 1]) + ((i + 1 - a) % 10 == 0 ? "\n" : " ");
        out += "\n";
    }

    // --- inline-аудио (MCP AudioContent появился в протоколе 2025-03-26)
    const bool wantInline = args.contains("inline") ? args.value("inline").toBool()
                                                    : (protoVer_ >= QString("2025-03-26"));
    if (wantInline && !samples.empty()) {
        QByteArray wav;
        writeWavBytes(wav, samples, rate);
        QJsonObject txt{{"type", "text"}, {"text", out}};
        QJsonObject au{{"type", "audio"},
                       {"data", QString::fromLatin1(wav.toBase64())},
                       {"mimeType", "audio/wav"}};
        return QJsonObject{{"content", QJsonArray{txt, au}}, {"isError", false}};
    }
    return textContent(out);
}

QJsonObject McpServer::tool_bk_state_save(const QJsonObject& args) {
    const QString slot = args.value("slot").toString();
    if (!slot.isEmpty()) {
        board_.saveStateMem(stateSlots_[slot]);
        return textContent(QString("Состояние сохранено в слот '%1' (%2 байт, в памяти).")
                               .arg(slot).arg(stateSlots_[slot].size()));
    }
    if (!board_.saveState(args.value("path").toString().toStdString())) return fail("save failed");
    return textContent("State saved to " + args.value("path").toString());
}

QJsonObject McpServer::tool_bk_state_load(const QJsonObject& args) {
    const QString slot = args.value("slot").toString();
    if (!slot.isEmpty()) {
        auto it = stateSlots_.find(slot);
        if (it == stateSlots_.end()) return fail("нет слота '" + slot + "'");
        if (!board_.loadStateMem(it->second)) return fail("слот повреждён");
        board_.setScanlineRender(board_.bk11());   // снимок мог сменить машину
        return textContent(QString("Состояние восстановлено из слота '%1'.\n%2").arg(slot).arg(regsText()));
    }
    if (!board_.loadState(args.value("path").toString().toStdString())) return fail("load failed");
    board_.setScanlineRender(board_.bk11());
    return textContent(QString("State restored (%1).\n").arg(QString::fromUtf8(bk::Board::machineName(board_.machine())))
                       + regsText());
}

QJsonObject McpServer::tool_bk_symbols(const QJsonObject& args) {
    int n = board_.loadSymbols(args.value("path").toString().toStdString());
    if (n < 0) return fail("cannot open " + args.value("path").toString());
    return textContent(QString("Loaded %1 symbols from %2.").arg(n).arg(args.value("path").toString()));
}

QJsonObject McpServer::tool_bk_hotspots(const QJsonObject& args) {
    int count = args.value("count").toInt(20);
    std::vector<std::pair<uint32_t, uint16_t>> hot;
    for (int a = 0; a < 0x10000; a += 2) {
        uint32_t c = board_.trace().execCount((uint16_t)a);
        if (c) hot.push_back({c, (uint16_t)a});
    }
    std::sort(hot.rbegin(), hot.rend());
    QString out = QString("Hot instructions (%1 unique executed):\n").arg(hot.size());
    for (int i = 0; i < count && i < (int)hot.size(); ++i) {
        uint16_t a = hot[i].second;
        bk::DisasmLine d = bk::disasm(board_.memory(), a, &board_.symbols());
        QString sym; const std::string* it = symAt(a);
        if (it) sym = QString(" <%1>").arg(QString::fromStdString(*it));
        out += QString("%1%2  %3  x%4\n").arg(oct6(a)).arg(sym).arg(QString::fromStdString(d.text)).arg(hot[i].first);
    }
    return textContent(out);
}

QJsonObject McpServer::tool_bk_watch(const QJsonObject& args) {
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    QString mode = args.value("mode").toString("write").toLower();
    bool r = (mode == "read" || mode == "rw"), w = (mode == "write" || mode == "rw");
    if (!r && !w) w = true;
    board_.addWatch(a, r, w);
    return textContent(QString("Watch set at %1 (%2%3). Run bk_run / bk_run_until to trigger.")
        .arg(oct6(a)).arg(r ? "R" : "").arg(w ? "W" : ""));
}

QJsonObject McpServer::tool_bk_unwatch(const QJsonObject& args) {
    if (args.value("all").toBool()) { board_.clearWatches(); return textContent("All watchpoints removed."); }
    uint16_t a; QString err; if (!resolveAddr(args, "addr", a, err)) return fail(err);
    board_.removeWatch(a);
    return textContent("Watch removed at " + oct6(a));
}

QJsonObject McpServer::tool_bk_watchpoints(const QJsonObject&) {
    QString out = "Watchpoints:\n";
    for (auto& kv : board_.watchpoints())
        out += QString("  %1  %2%3\n").arg(oct6(kv.first))
                   .arg(kv.second & 1 ? "R" : "").arg(kv.second & 2 ? "W" : "");
    if (board_.watchpoints().empty()) out += "  (none)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_backtrace(const QJsonObject& args) {
    int depth = args.value("depth").toInt(24);
    const bk::Memory& mem = board_.memory();
    auto sym = [&](uint16_t x) {
        const std::string* it = symAt(x);
        return it ? QString(" <%1>").arg(QString::fromStdString(*it)) : QString();
    };
    uint16_t pc = board_.cpu().pc();

    // Preferred: the exact shadow call stack from the call tracker (JSR/return
    // + SP resync). Falls back to a heuristic stack scan if it's empty.
    std::vector<bk::Trace::Span> open;
    board_.trace().openFrames(open);
    if (!open.empty()) {
        QString out = "Call stack (from the call tracker, innermost first):\n";
        out += QString("  #0  PC=%1%2  %3\n").arg(oct6(pc)).arg(sym(pc))
                   .arg(QString::fromStdString(bk::disasm(mem, pc).text));
        int frame = 1;
        for (auto it = open.rbegin(); it != open.rend() && frame <= depth; ++it, ++frame)
            out += QString("  #%1  %2%3  (depth %4)\n").arg(frame).arg(oct6(it->func)).arg(sym(it->func)).arg(it->depth);
        return textContent(out);
    }

    QString out = "Call stack (heuristic, scanning the stack for JSR return addresses):\n";
    out += QString("  #0  %1%2  %3   ; PC\n").arg(oct6(pc)).arg(sym(pc))
               .arg(QString::fromStdString(bk::disasm(mem, pc).text));
    int frame = 1;
    uint16_t sp = board_.cpu().sp();
    for (int i = 0; i < 1024 && frame < depth; i += 2) {
        uint16_t addr = (uint16_t)(sp + i);
        if (addr < sp) break;                       // wrapped past the top of memory
        uint16_t w = mem.peekWord(addr);
        if (w & 1) continue;                        // return addresses are even
        uint16_t jsrAt = 0; bool ok = false;        // JSR whose length lands exactly at w
        for (int back = 2; back <= 4; back += 2) {
            uint16_t j = (uint16_t)(w - back);
            const bk::InstrInfo in = bk::instrInfo(mem, j);
            if (in.flow == bk::Flow::Call && (uint16_t)(j + in.words * 2) == w) { jsrAt = j; ok = true; break; }
        }
        if (!ok) continue;
        out += QString("  #%1  %2%3  (call at %4)\n").arg(frame).arg(oct6(w)).arg(sym(w)).arg(oct6(jsrAt));
        ++frame;
    }
    if (frame == 1) out += "  (no return addresses found — leaf routine or non-JSR flow)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_search_mem(const QJsonObject& args) {
    const bk::Memory& mem = board_.memory();
    uint16_t start = 0, end = 0177777; QString err;
    if (args.contains("start") && !resolveAddr(args, "start", start, err)) return fail(err);
    if (args.contains("end")   && !resolveAddr(args, "end",   end,   err)) return fail(err);
    int maxHits = args.value("max").toInt(64);
    std::vector<uint8_t> pat;
    if (args.contains("text")) { QByteArray b = args.value("text").toString().toLatin1(); for (char c : b) pat.push_back((uint8_t)c); }
    else if (args.contains("bytes")) { for (auto v : args.value("bytes").toArray()) pat.push_back((uint8_t)(v.toInt() & 0xFF)); }
    else if (args.contains("byte")) { long n; if (!parseNumber(args.value("byte"), n)) return fail("bad byte"); pat.push_back((uint8_t)(n & 0xFF)); }
    else if (args.contains("word")) { long n; if (!parseNumber(args.value("word"), n)) return fail("bad word"); pat.push_back((uint8_t)(n & 0xFF)); pat.push_back((uint8_t)((n >> 8) & 0xFF)); }
    else return fail("give one of: word, byte, bytes, text");
    QString out = QString("Search (%1 bytes) in [%2..%3]:\n").arg(pat.size()).arg(oct6(start)).arg(oct6(end));
    int hits = 0;
    for (uint32_t a = start; pat.size() && a + pat.size() - 1 <= end && hits < maxHits; ++a) {
        bool m = true;
        for (size_t k = 0; k < pat.size(); ++k) if (mem.peekByte((uint16_t)(a + k)) != pat[k]) { m = false; break; }
        if (m) { out += "  " + oct6((uint16_t)a) + "\n"; ++hits; }
    }
    out += hits ? (hits >= maxHits ? QString("  ... (stopped at %1)\n").arg(maxHits) : QString())
                : QString("  (no matches)\n");
    return textContent(out);
}

QJsonObject McpServer::tool_bk_diff_mem(const QJsonObject& args) {
    const bk::Memory& mem = board_.memory();
    QString action = args.value("action").toString("diff").toLower();
    if (action == "save") {
        memSnap_.assign(0x10000, 0);
        for (int a = 0; a < 0x10000; ++a) memSnap_[a] = mem.peekByte((uint16_t)a);
        return textContent("Snapshot saved (64 KB). Do an action, then bk_diff_mem action=diff.");
    }
    if (memSnap_.size() != 0x10000) return fail("no snapshot — call bk_diff_mem action=save first");
    uint16_t start = 0, end = 0177777; QString err;
    if (args.contains("start") && !resolveAddr(args, "start", start, err)) return fail(err);
    if (args.contains("end")   && !resolveAddr(args, "end",   end,   err)) return fail(err);
    int maxCells = args.value("max").toInt(64);
    QString out = QString("Changed bytes in [%1..%2]:\n").arg(oct6(start)).arg(oct6(end));
    int n = 0;
    for (uint32_t a = start; a <= end && n < maxCells; ++a) {
        uint8_t cur = mem.peekByte((uint16_t)a);
        if (cur != memSnap_[a]) {
            out += QString("  %1: %2 -> %3\n").arg(oct6((uint16_t)a))
                       .arg(QString::asprintf("%03o", memSnap_[a])).arg(QString::asprintf("%03o", cur));
            ++n;
        }
    }
    out += n ? (n >= maxCells ? QString("  ... (stopped at %1; narrow with start/end)\n").arg(maxCells) : QString())
             : QString("  (no changes)\n");
    return textContent(out);
}

void McpServer::syncCyrState() {
    if (const int st = bk::systemCyrillic(board_); st >= 0) cyrState_ = st;
}

QJsonObject McpServer::tool_bk_type(const QJsonObject& args) {
    // Набор как у человека — см. bk::typeText (Typist.h): удержание клавиши, пауза,
    // ожидание EMT 6 монитора, РУС/ЛАТ по признаку системы.
    const bk::TypeResult r = bk::typeText(board_, args.value("text").toString().toStdString(), cyrState_,
                                          args.value("hold_frames").toInt(2), args.value("gap_frames").toInt(2),
                                          args.value("max_frames").toInt(600));
    return textContent(QString("Набрано %1/%2 символов (%3 кодов) за %4 кадров (регистр: %5).\n%6")
        .arg(r.chars).arg(r.total).arg(r.codes).arg(r.frames).arg(cyrState_ ? "РУС" : "ЛАТ").arg(regsText()));
}

QJsonObject McpServer::callersOrCallees(const QJsonObject& args, const QString& name) {
    uint16_t target; QString err; if (!resolveAddr(args, "addr", target, err)) return fail(err);
    const bk::Memory& mem = board_.memory();
    const std::set<uint16_t> subs = board_.trace().callTargets(mem);   // точки входа = цели JSR
    auto funcOf = [&](uint16_t x) { return bk::Trace::funcOf(subs, x); };
    auto sym = [&](uint16_t x) { const std::string* it = symAt(x); return it ? QString(" <%1>").arg(QString::fromStdString(*it)) : QString(); };
    std::map<uint16_t, uint32_t> agg;
    for (auto& e : board_.trace().edges()) {
        const uint16_t from = bk::Trace::edgeFrom(e.first), to = bk::Trace::edgeTo(e.first);
        if (!bk::isJsr(mem.peekWord(from))) continue;
        if (name == "bk_callers") { if (to == target) agg[funcOf(from)] += e.second; }
        else                      { if (funcOf(from) == target) agg[to] += e.second; }
    }
    std::vector<std::pair<uint32_t, uint16_t>> v;
    for (auto& kv : agg) v.push_back({kv.second, kv.first});
    std::sort(v.rbegin(), v.rend());
    QString out = QString(name == "bk_callers" ? "Callers of %1%2:\n" : "Callees of %1%2:\n").arg(oct6(target)).arg(sym(target));
    for (auto& p : v) out += QString("  %1%2  x%3\n").arg(oct6(p.second)).arg(sym(p.second)).arg(p.first);
    if (v.empty()) out += "  (none recorded — run the game so calls are traced)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_callers(const QJsonObject& args) { return callersOrCallees(args, "bk_callers"); }

QJsonObject McpServer::tool_bk_callees(const QJsonObject& args) { return callersOrCallees(args, "bk_callees"); }

QJsonObject McpServer::tool_bk_frames(const QJsonObject&) {
    const auto& fb = board_.frameBoundaries();
    if (fb.size() < 2) return textContent("Not enough frame boundaries recorded "
        "(the game may pace in free-running mode, or hasn't run yet).");
    uint64_t avg = (fb.back() - fb.front()) / (fb.size() - 1), mn = ~0ull, mx = 0;
    for (size_t i = 1; i < fb.size(); ++i) { uint64_t d = fb[i] - fb[i - 1]; mn = std::min(mn, d); mx = std::max(mx, d); }
    const double tpm = board_.cpuFreqHz() / 1000.0;   // тактов в миллисекунде
    auto ms = [tpm](uint64_t t) { return t / tpm; };
    return textContent(QString("Frames: %1  avg %2 ms (%3 fps)  min %4 ms  max %5 ms  jitter %6 ms")
        .arg(fb.size()).arg(ms(avg), 0, 'f', 2).arg(avg ? double(board_.cpuFreqHz()) / avg : 0, 0, 'f', 1)
        .arg(ms(mn), 0, 'f', 2).arg(ms(mx), 0, 'f', 2).arg(ms(mx - mn), 0, 'f', 2));
}

QJsonObject McpServer::tool_bk_coverage(const QJsonObject& args) {
    uint16_t start = 0, end = 0177777; QString err;
    if (args.contains("start") && !resolveAddr(args, "start", start, err)) return fail(err);
    if (args.contains("end")   && !resolveAddr(args, "end",   end,   err)) return fail(err);
    int nGaps = args.value("gaps").toInt(12);
    auto& tr = board_.trace();
    int nWords = (end - start) / 2 + 1;
    std::vector<char> covered(nWords, 0);
    uint64_t execInstrs = 0;
    for (uint32_t a = start; a <= end; a += 2) {
        uint32_t c = tr.execCount((uint16_t)a);
        if (!c) continue;
        execInstrs += c;
        int len = bk::disasm(board_.memory(), (uint16_t)a).words;   // cover all instruction words
        for (int w = 0; w < len; ++w) { uint32_t wa = a + w * 2; if (wa >= start && wa <= end) covered[(wa - start) / 2] = 1; }
    }
    int cov = 0; for (char x : covered) cov += x;
    std::vector<std::pair<uint16_t, int>> gaps;
    int gs = -1;
    for (int i = 0; i < nWords; ++i) {
        if (!covered[i]) { if (gs < 0) gs = i; }
        else if (gs >= 0) { gaps.push_back({(uint16_t)(start + gs * 2), i - gs}); gs = -1; }
    }
    if (gs >= 0) gaps.push_back({(uint16_t)(start + gs * 2), nWords - gs});
    std::sort(gaps.begin(), gaps.end(), [](auto& x, auto& y) { return x.second > y.second; });
    QString out = QString("Coverage [%1..%2]: %3/%4 words are code (%5%), %6 instructions executed.\n"
                          "Largest un-executed gaps (data or dead code):\n")
        .arg(oct6(start)).arg(oct6(end)).arg(cov).arg(nWords)
        .arg(nWords ? 100.0 * cov / nWords : 0, 0, 'f', 1).arg(execInstrs);
    for (int i = 0; i < nGaps && i < (int)gaps.size(); ++i)
        out += QString("  %1..%2  (%3 words)\n").arg(oct6(gaps[i].first))
                   .arg(oct6((uint16_t)(gaps[i].first + gaps[i].second * 2 - 2))).arg(gaps[i].second);
    if (gaps.empty()) out += "  (none)\n";
    return textContent(out);
}

// frames > 0: профиль только за отрезок — обнулить, прогнать N кадров (с input).
bool McpServer::profileWindow(const QJsonObject& args, QString& note, QString& err) {
    const int frames = args.value("frames").toInt(0);
    if (frames <= 0) return true;
    std::vector<InputStep> script;
    if (args.contains("input") && !parseInputScript(args.value("input").toArray(), script, err))
        return false;
    board_.trace().flameZero();
    board_.trace().execClear();
    note = runText(runFrames(frames, script)) + "\n";
    return true;
}

QJsonObject McpServer::tool_bk_profile_reset(const QJsonObject&) {
    board_.trace().flameZero();
    board_.trace().execClear();
    return textContent("Profile cleared: call-tree ticks and instruction counters (bk_hotspots) "
                       "are zero; the current call stack is kept.");
}

QJsonObject McpServer::tool_bk_calltree(const QJsonObject& args) {
    QString note, err;
    if (!profileWindow(args, note, err)) return fail(err);
    const auto& flame = board_.trace().flame();
    const int maxDepth = std::max(1, args.value("depth").toInt(8));
    const double minPct = args.value("min_pct").toDouble(1.0);
    const int flatN = std::max(0, args.value("flat").toInt(10));
    // Узлы добавляются после родителя, поэтому обратный проход копит inclusive.
    std::vector<uint64_t> incl(flame.size());
    for (size_t i = flame.size(); i-- > 0;) {
        incl[i] += flame[i].self;
        if (flame[i].parent >= 0) incl[flame[i].parent] += incl[i];
    }
    const uint64_t total = incl.empty() ? 0 : incl[0];
    if (total == 0) return fail("no profile data — run the program first (or pass frames)");
    auto pct = [&](uint64_t v) { return 100.0 * double(v) / double(total); };
    auto label = [&](uint16_t fn) {
        const std::string* it = symAt(fn);
        return it ? QString("%1 <%2>").arg(oct6(fn)).arg(QString::fromStdString(*it)) : oct6(fn);
    };
    std::vector<int> roots;
    uint16_t focus = 0;
    if (args.contains("addr")) {
        QString e; if (!resolveAddr(args, "addr", focus, e)) return fail(e);
        for (size_t i = 1; i < flame.size(); ++i) {
            if (flame[i].func != focus || !incl[i]) continue;
            bool nested = false;                      // только внешние вхождения — без двойного счёта
            for (int p = flame[i].parent; p > 0 && !nested; p = flame[p].parent) nested = flame[p].func == focus;
            if (!nested) roots.push_back((int)i);
        }
        if (roots.empty()) return fail("function " + oct6(focus) + " has no ticks in the profile");
        std::sort(roots.begin(), roots.end(), [&](int a, int b) { return incl[a] > incl[b]; });
    } else roots.push_back(0);

    QString out = note + QString("Call tree: %1 ticks (%2 frames of %4)%3. incl% / self% / incl ticks:\n")
        .arg(total).arg(double(total) / board_.ticksPerFrame(), 0, 'f', 1)
        .arg(args.contains("addr") ? " — subtrees of " + label(focus) : QString())
        .arg(board_.ticksPerFrame());
    int hidden = 0;
    std::function<void(int, int)> walk = [&](int n, int d) {
        QString fn = n == 0 ? QString("(top level)") : label(flame[n].func);
        out += QString("%1%2%  %3%  %4  %5\n").arg(QString(d * 2, ' '))
            .arg(pct(incl[n]), 5, 'f', 1).arg(pct(flame[n].self), 5, 'f', 1).arg(incl[n], 9).arg(fn);
        if (d + 1 >= maxDepth) { if (!flame[n].kids.empty()) ++hidden; return; }
        std::vector<int> kids;
        for (auto& k : flame[n].kids) if (incl[k.second]) kids.push_back(k.second);
        std::sort(kids.begin(), kids.end(), [&](int a, int b) { return incl[a] > incl[b]; });
        for (int k : kids) { if (pct(incl[k]) < minPct) { ++hidden; continue; } walk(k, d + 1); }
    };
    for (int r : roots) walk(r, 0);
    if (hidden) out += QString("  (%1 branches hidden by depth=%2 / min_pct=%3)\n").arg(hidden).arg(maxDepth).arg(minPct);

    if (flatN > 0) {                                  // плоский топ по собственному времени
        std::unordered_map<uint16_t, uint64_t> self;
        for (size_t i = 1; i < flame.size(); ++i) self[flame[i].func] += flame[i].self;
        std::vector<std::pair<uint64_t, uint16_t>> v;
        for (auto& kv : self) if (kv.second) v.push_back({kv.second, kv.first});
        std::sort(v.rbegin(), v.rend());
        out += "Top functions by self time:\n";
        for (int i = 0; i < flatN && i < (int)v.size(); ++i)
            out += QString("  %1%  %2  %3\n").arg(pct(v[i].first), 5, 'f', 1).arg(v[i].first, 9).arg(label(v[i].second));
    }
    return textContent(out);
}

QJsonObject McpServer::tool_bk_profile(const QJsonObject& args) {
    QString note, err;
    if (!profileWindow(args, note, err)) return fail(err);
    QString path = args.value("path").toString();
    const auto& flame = board_.trace().flame();
    if (flame.size() < 2) return fail("no profile data — the call tree is empty (run the game first)");
    FILE* f = std::fopen(path.toStdString().c_str(), "wb");
    if (!f) return fail("cannot open " + path);
    auto label = [&](uint16_t fn) -> std::string {
        const std::string* it = symAt(fn); if (it) return *it;
        char b[8]; std::snprintf(b, sizeof(b), "%06o", fn); return b;
    };
    int lines = 0;
    for (size_t i = 1; i < flame.size(); ++i) {
        if (flame[i].self == 0) continue;
        std::vector<uint16_t> path;                  // node -> root
        for (int cur = (int)i; cur > 0; cur = flame[cur].parent) path.push_back(flame[cur].func);
        std::string stack = "root";
        for (auto it = path.rbegin(); it != path.rend(); ++it) { stack += ";"; stack += label(*it); }
        std::fprintf(f, "%s %llu\n", stack.c_str(), (unsigned long long)flame[i].self);
        ++lines;
    }
    std::fclose(f);
    return textContent(note + QString("Wrote %1 folded-stack lines to %2 (open in speedscope or flamegraph.pl).").arg(lines).arg(path));
}

QJsonObject McpServer::tool_bk_vram(const QJsonObject& args) {
    const bool mono = args.value("mono").toBool(false);
    if (args.value("mode").toString() == "index") {
        // Точная форма спрайта: читаем ВОЗУ напрямую (0040000, 64 байта на
        // строку) и печатаем индекс палитры 0-3 на пиксель БК. Мимо Screen —
        // значит без скролла и без удвоения пикселей до 512.
        const int maxX = mono ? 512 : 256;
        int x0 = std::clamp(args.value("x").toInt(0), 0, maxX - 1);
        int y0 = std::clamp(args.value("y").toInt(0), 0, 255);
        int w  = std::clamp(args.value("w").toInt(64), 1, maxX - x0);
        int h  = std::clamp(args.value("h").toInt(32), 1, 256 - y0);
        if (w * h > 8192) { h = std::max(1, 8192 / w); }   // не топить ответ
        const uint8_t* vram = board_.memory().videoRam();
        QString grid;
        for (int y = y0; y < y0 + h; ++y) {
            const uint8_t* line = vram + y * 64;
            for (int x = x0; x < x0 + w; ++x) {
                if (mono) grid += ((line[x >> 3] >> (x & 7)) & 1) ? '1' : '.';
                else {
                    const int v = (line[x >> 2] >> ((x & 3) * 2)) & 3;
                    grid += v ? QChar('0' + v) : QChar('.');
                }
            }
            grid += "\n";
        }
        return textContent(QString("ВОЗУ %1, окно x=%2 y=%3 w=%4 h=%5 "
                                   "(индексы палитры 0-3, '.'=0=фон):\n%6")
            .arg(mono ? "моно 512x256" : "цвет 256x256 (на экране пиксели удвоены до 512)")
            .arg(x0).arg(y0).arg(w).arg(h).arg(grid));
    }
    int cols = std::clamp(args.value("width").toInt(64), 16, 160);
    board_.screen().setColorMode(!mono);
    board_.screen().render(board_.memory());
    const uint32_t* px = board_.screen().pixels();
    const int W = bk::Screen::TEX_W, H = bk::Screen::TEX_H;
    int nonblack = 0, minx = W, miny = H, maxx = -1, maxy = -1;
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x)
        if (px[y * W + x] & 0xFFFFFF) { ++nonblack; minx = std::min(minx, x); maxx = std::max(maxx, x); miny = std::min(miny, y); maxy = std::max(maxy, y); }
    int rows = std::max(1, cols * H / (W * 2));       // chars are ~2x taller than wide
    const char* ramp = " .:-=+*#%@";
    QString grid;
    for (int cy = 0; cy < rows; ++cy) {
        for (int cx = 0; cx < cols; ++cx) {
            int x0 = cx * W / cols, x1 = (cx + 1) * W / cols, y0 = cy * H / rows, y1 = (cy + 1) * H / rows;
            long sum = 0, cnt = 0;
            for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
                uint32_t p = px[y * W + x];
                sum += (((p >> 16) & 255) * 30 + ((p >> 8) & 255) * 59 + (p & 255) * 11) / 100; ++cnt;
            }
            grid += ramp[std::clamp(int(cnt ? sum / cnt : 0) * 9 / 255, 0, 9)];
        }
        grid += "\n";
    }
    QString head = QString("Screen %1x%2, non-black %3 px").arg(W).arg(H).arg(nonblack);
    if (maxx >= 0) head += QString(", bbox (%1,%2)-(%3,%4)").arg(minx).arg(miny).arg(maxx).arg(maxy);
    return textContent(head + ":\n" + grid);
}

QJsonObject McpServer::tool_bk_ocr(const QJsonObject& args) {
    // Распознать текст по знакоместам: сравнить каждое знакоместо с глифами
    // знакогенератора (по умолчанию — таблица ПЗУ монитора по адресу 0112036).
    if (args.value("frames").toInt(0) > 0) runFrames(args.value("frames").toInt(0));

    std::vector<uint8_t> bits;
    bk::screenBitmap(board_.memory(), board_.peekReg(0177664), bits);

    bk::OcrOptions o;
    QString err;
    const QString mode = args.value("mode").toString("auto").toLower();
    bool fixedMode = false;
    if (mode == "narrow" || mode == "64") { o.wide = false; fixedMode = true; }
    else if (mode == "wide" || mode == "32") { o.wide = true; fixedMode = true; }
    else if (mode != "auto" && !mode.isEmpty()) return fail("mode: auto|narrow|wide");
    if (!fixedMode) {
        // Подсказка от самой машины: ячейка 0162 (DSIMB) — ширина знакоместа в
        // байтах, 1 = 64 символа, 2 = 32. Задаёт стартовый режим, но перебор
        // всё равно проверит оба — игры драйвером монитора не пользуются.
        const uint16_t dsimb = board_.memory().peekWord(0162);
        o.wide = (dsimb == 2);
    }
    const bool fixedY0 = args.contains("y");
    o.x0 = args.value("x").toInt(0);
    o.y0 = args.value("y").toInt(0);
    o.cols = args.value("cols").toInt(0);
    o.rows = args.value("rows").toInt(0);
    o.cellW = args.value("cell_w").toInt(0);
    o.glyphW = std::clamp(args.value("glyph_w").toInt(8), 1, 8);
    o.fontHeight = std::clamp(args.value("cell_h").toInt(bk::BK_FONT_HEIGHT), 1, 16);
    o.tolerance = std::clamp(args.value("tolerance").toInt(6), 0, 80);
    o.allowInverse = args.value("inverse").toBool(true);
    // БК-0011М: шрифт БОС из ПЗУ 325, без «дыры» 0200..0237.
    if (board_.bk11() && !args.contains("font_addr")) bk::useBk11Font(o, board_.memory());
    if (args.contains("font_addr")) {
        o.fontBytes = nullptr;
        if (!resolveAddr(args, "font_addr", o.fontAddr, err)) return fail(err);
        o.bkLayout = false;            // своя таблица — без «дыры» 0200..0237
        long fb = 020;
        if (args.contains("font_base")) parseNumber(args.value("font_base"), fb);
        o.fontBase = (uint16_t)(fb & 0377);
        o.fontCount = args.value("font_count").toInt(0);
    }

    const bk::OcrResult r = ocrAuto(board_.memory(), bits, o, fixedMode, fixedY0);
    if (r.rows <= 0 || r.cols <= 0) return fail("пустая сетка знакомест — проверьте x/y/cols/rows");

    QString out = QString("Текст с экрана: режим %1 (%2 симв./строку, знакоместо %3x%4), "
                          "сетка %5x%6 от точки (%7,%8).\n"
                          "Знакомест непустых %9, распознано %10, не опознано %11%12.\n")
        .arg(r.opt.wide ? "широкий" : "узкий")
        .arg(512 / (r.opt.cellW > 0 ? r.opt.cellW : (r.opt.wide ? 16 : 8)))
        .arg(r.opt.cellW > 0 ? r.opt.cellW : (r.opt.wide ? 16 : 8)).arg(r.opt.fontHeight)
        .arg(r.cols).arg(r.rows).arg(r.opt.x0).arg(r.opt.y0)
        .arg(r.nonBlank).arg(r.recognised).arg(r.unknown)
        .arg(r.inverted ? QString(" (инверсных %1)").arg(r.inverted) : QString());
    if (r.nonBlank && r.recognised == 0)
        out += "Ни одно знакоместо не совпало со знакогенератором — вероятно, игра рисует\n"
               "своим шрифтом: укажите font_addr (и font_base/font_count) либо поднимите tolerance.\n";
    out += "----\n";
    out += QString::fromUtf8(r.text().c_str());
    out += "----";

    if (args.value("codes").toBool(false)) {
        out += "\nВосьмеричные коды по знакоместам (?? — не опознано):\n";
        for (int row = 0; row < r.rows; ++row) {
            QString line = QString("%1:").arg(row, 2);
            for (int col = 0; col < r.cols; ++col) {
                const bk::OcrCell& c = r.cells[(size_t)row * r.cols + col];
                line += c.ok ? QString(" %1").arg(oct6(c.code).right(3)) : QString(" ???");
            }
            out += line + "\n";
        }
    }
    return textContent(out);
}

QString McpServer::tapeText() {
    const bk::Tape& tp = board_.tape();
    const uint64_t now = board_.totalTicks();
    if (!tp.loaded()) return "Магнитофон пуст: EMT 36 обслуживается файлами хоста.";
    const bk::TapeImage& img = *tp.image();
    auto mmss = [](double t) { return QString::asprintf("%02d:%04.1f", int(t) / 60, t - 60 * (int(t) / 60)); };
    QString s = QString("Кассета %1: %2 / %3, %4%5; двигатель %6, ДУ %7, автопуск %8%9.")
        .arg(QString::fromStdString(img.path)).arg(mmss(tp.seconds(now))).arg(mmss(img.seconds()))
        .arg(tp.moving(now) ? "лента идёт" : "лента стоит")
        .arg(tp.playing() ? (tp.autoStarted() ? " (автопуск)" : " (нажато «Воспроизведение»)") : "")
        .arg(tp.motor() ? "вкл" : "выкл").arg(tp.remote() ? "вкл" : "выкл").arg(tp.autoStart() ? "вкл" : "выкл")
        .arg(tp.inverted() ? ", сигнал инвертирован" : "");
    const int f = tp.fileAt(tp.position(now));
    if (f >= 0) {
        const bk::TapeFile& tf = img.files[f];
        s += QString(" Под головкой или позади: файл %1 «%2»%3.").arg(f + 1).arg(QString::fromStdString(tf.name))
                 .arg(tp.position(now) >= tf.end ? " (пройден)" : "");
    }
    s += " EMT 36 читает драйвер ПЗУ с ленты.";
    return s;
}

QJsonObject McpServer::tool_bk_tape(const QJsonObject& args) {
    const QString action = args.value("action").toString("status");
    bk::Tape& tp = board_.tape();
    const uint64_t now = board_.totalTicks();
    if (args.contains("remote")) tp.setRemote(args.value("remote").toBool(), now);
    if (args.contains("autostart")) tp.setAutoStart(args.value("autostart").toBool());
    if (args.contains("invert")) tp.setInverted(args.value("invert").toBool());
    auto needTape = [&]() { return tp.loaded() ? QString() : QString("магнитофон пуст (action insert)"); };
    auto fileArg = [&](int& n, QString& err) {
        n = args.value("file").toInt(0);
        if (n < 1 || n > static_cast<int>(tp.image()->files.size())) {
            err = QString("file — номер файла на кассете, от 1 до %1").arg(tp.image()->files.size());
            return false;
        }
        return true;
    };
    QString prefix;
    bool catalogue = action == "list";
    if (action == "insert") {
        const QString path = args.value("path").toString();
        if (path.isEmpty()) return fail("insert: нужен path (.wav)");
        std::string err;
        if (!board_.insertTape(path.toStdString(), err)) return fail(QString::fromStdString(err));
        if (args.value("play").toBool(false)) tp.play(now);
        catalogue = true;
    } else if (action == "eject") {
        board_.ejectTape();
    } else if (action == "play" || action == "stop" || action == "rewind" || action == "seek"
               || action == "run" || action == "save" || action == "list") {
        if (const QString e = needTape(); !e.isEmpty()) return fail(e);
        if (action == "play") tp.play(now);
        else if (action == "stop") tp.stop(now);
        else if (action == "rewind") tp.seek(0, now);
        else if (action == "seek") {
            if (args.contains("seconds")) {
                tp.seek(static_cast<uint64_t>(std::max(0.0, args.value("seconds").toDouble()) * tp.image()->rate), now);
            } else {
                int n; QString err;
                if (!fileArg(n, err)) return fail(err);
                tp.seek(tp.image()->files[n - 1].start, now);
            }
        } else if (action == "save") {
            int n; QString err;
            if (!fileArg(n, err)) return fail(err);
            const QString path = args.value("path").toString();
            if (path.isEmpty()) return fail("save: нужен path (.BIN)");
            const bk::TapeFile& f = tp.image()->files[n - 1];
            if (!bk::saveTapeFileBin(f, path.toStdString())) return fail("не записался " + path);
            prefix = QString("Файл %1 «%2» сохранён в %3: адрес %4, длина %5%6.\n").arg(n)
                .arg(QString::fromStdString(f.name)).arg(path).arg(oct6(f.addr)).arg(oct6(f.data.size()))
                .arg(f.crcOk() ? "" : " (КС не сошлась или файл оборван)");
        } else if (action == "run") {
            bool moved = false;
            const RunOutcome r = runFrames(args.value("frames").toInt(6000), {}, {}, [&]() {
                const bool m = board_.tape().moving(board_.totalTicks());
                moved |= m;
                return moved && !m;
            });
            prefix = runText(r) + (moved ? "" : " Лента так и не тронулась (драйвер ПЗУ не читал её; "
                                                "свой загрузчик — action play).") + "\n" + regsText() + "\n";
        }
    } else if (action != "status") {
        return fail("action: status, list, insert, eject, play, stop, rewind, seek, run или save");
    }
    QString out = prefix + tapeText();
    if (catalogue && tp.loaded()) out += "\n" + QString::fromStdString(bk::tapeCatalog(*tp.image()));
    return textContent(out);
}

QJsonObject McpServer::tool_bk_mouse(const QJsonObject& args) {
    bk::MarsMouse& m = board_.mouse();
    if (args.contains("enable")) m.setEnabled(args.value("enable").toBool());
    const bool input = args.contains("dx") || args.contains("dy") || args.contains("left")
                       || args.contains("right") || args.contains("release");
    if (input && !m.enabled()) return fail("мышь не подключена — {\"enable\": true}");
    m.move(args.value("dx").toInt(0), args.value("dy").toInt(0));
    bool left = m.buttons() & 040, right = m.buttons() & 0100;
    if (args.contains("left")) left = args.value("left").toBool();
    if (args.contains("right")) right = args.value("right").toBool();
    if (args.value("release").toBool(false)) left = right = false;
    m.setButtons(left, right);
    QString out;
    if (const int frames = args.value("frames").toInt(0); frames > 0) out = runText(runFrames(frames)) + "\n";
    out += m.enabled()
        ? QString("Мышь «Марсианка» подключена: в запасе шагов X %1, Y %2; кнопки: %3; на чтении порта "
                  "0177714 сейчас %4 (вместе с джойстиком).")
              .arg(m.pendingX()).arg(m.pendingY())
              .arg(left && right ? "обе" : left ? "левая" : right ? "правая" : "отпущены")
              .arg(oct6(board_.peekReg(0177714)))
        : QString("Мышь «Марсианка» не подключена.");
    return textContent(out);
}

QJsonObject McpServer::tool_bk_emt_log(const QJsonObject& args) {
    int count = args.value("count").toInt(40);
    const auto& log = board_.emtLog();
    static const char* cmds[] = {"STOP", "START", "WRITE", "READ", "FICT_READ"};
    static const char* resp[] = {"OK", "INCORRECT_NAME", "CRC_ERROR", "STOP"};
    QString out = QString("EMT 36 file operations (%1 recorded):\n").arg(log.size());
    int shown = 0, startIdx = std::max(0, (int)log.size() - count);
    for (int i = startIdx; i < (int)log.size(); ++i, ++shown) {
        const auto& e = log[i];
        out += QString("  %1 '%2'  addr=%3 len=%4  -> %5\n")
                   .arg(e.cmd < 5 ? cmds[e.cmd] : "?", -9)
                   .arg(QString::fromStdString(e.name), -16)
                   .arg(oct6(e.addr)).arg(oct6(e.len))
                   .arg(e.response < 4 ? resp[e.response] : "?");
    }
    if (log.empty()) out += "  (none — no EMT 36 file I/O yet)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_xrefs(const QJsonObject& args) {
    uint16_t target; QString err; if (!resolveAddr(args, "addr", target, err)) return fail(err);
    const bk::Memory& mem = board_.memory();
    auto sym = [&](uint16_t x) { const std::string* it = symAt(x); return it ? QString(" <%1>").arg(QString::fromStdString(*it)) : QString(); };
    auto kind = [&](uint16_t ir) -> const char* {
        switch (bk::instrFlow(ir)) {
        case bk::Flow::Call:   return "call";
        case bk::Flow::Jump:   return "jump";
        case bk::Flow::Branch: return "branch";
        case bk::Flow::Return: return "return";
        case bk::Flow::Trap:   return "trap";
        default:               return "flow";
        }
    };
    std::vector<std::tuple<uint32_t, uint16_t, const char*>> to, from;
    for (auto& e : board_.trace().edges()) {
        const uint16_t f = bk::Trace::edgeFrom(e.first), t2 = bk::Trace::edgeTo(e.first);
        if (t2 == target) to.push_back({e.second, f, kind(mem.peekWord(f))});
        if (f == target)  from.push_back({e.second, t2, kind(mem.peekWord(f))});
    }
    std::sort(to.rbegin(), to.rend()); std::sort(from.rbegin(), from.rend());
    QString out = QString("Cross-references for %1%2:\n  TO here (callers/jumps):\n").arg(oct6(target)).arg(sym(target));
    for (auto& x : to)   out += QString("    %1%2  %3  x%4\n").arg(oct6(std::get<1>(x))).arg(sym(std::get<1>(x))).arg(std::get<2>(x)).arg(std::get<0>(x));
    if (to.empty()) out += "    (none recorded)\n";
    out += "  FROM here (targets):\n";
    for (auto& x : from) out += QString("    %1%2  %3  x%4\n").arg(oct6(std::get<1>(x))).arg(sym(std::get<1>(x))).arg(std::get<2>(x)).arg(std::get<0>(x));
    if (from.empty()) out += "    (none recorded)\n";
    // Статически — как «X» отладчика GUI: и ветки, которые ещё не исполнялись.
    const std::vector<uint16_t> st = bk::staticXrefs(mem, target, 33);
    out += "  Static references (every word tried as an instruction):\n";
    for (size_t k = 0; k < st.size() && k < 32; ++k)
        out += QString("    %1%2  %3  %4\n").arg(oct6(st[k])).arg(sym(st[k]))
                   .arg(kind(mem.peekWord(st[k])))
                   .arg(QString::fromStdString(bk::disasm(mem, st[k], &board_.symbols()).text));
    if (st.size() > 32) out += "    … (more)\n";
    if (st.empty()) out += "    (none)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_io_state(const QJsonObject& args) {
    auto r = [&](uint16_t a) { return board_.peekReg(a); };
    uint16_t csr = r(0177712);
    QString timerBits;
    if (csr & 0020) timerBits += "RUN ";
    if (csr & 0002) timerBits += "CAP(free) ";
    if (csr & 0010) timerBits += "OS(oneshot) ";
    if (csr & 0004) timerBits += "MON ";
    if (csr & 0200) timerBits += "FL(underflow) ";
    uint16_t sys = r(0177716);
    const uint16_t port = r(0177714);
    return textContent(QString(
        "I/O state:\n"
        "  Keyboard  status 0177660=%1  data 0177662=%2  (%3)%4\n"
        "  Scroll    0177664=%5\n"
        "  Timer     limit 0177706=%6  count 0177710=%7  csr 0177712=%8 [%9]\n"
        "  Port      0177714=%10  [%11]  раскладка=%12\n"
        "  System    0177716=%13  (key-held bit6=%14)\n"
        "  Развёртка строка %15/320 %16%17%18")
        .arg(oct6(r(0177660))).arg(oct6(r(0177662))).arg(board_.keyReady() ? "code ready" : "empty")
        .arg(keyLabel(r(0177662)))
        .arg(oct6(r(0177664)))
        .arg(oct6(r(0177706))).arg(oct6(r(0177710))).arg(oct6(csr)).arg(timerBits.trimmed().isEmpty() ? "stopped" : timerBits.trimmed())
        .arg(oct6(port)).arg(QString::fromStdString(bk::joyDecode(joyStd_, port)))
        .arg(bk::joyStandardName(joyStd_))
        .arg(oct6(sys)).arg((sys & 0100) ? "1(up) — отпущена" : "0(down) — УДЕРЖИВАЕТСЯ")
        .arg(board_.vp037().scanline())
        .arg(board_.vp037().vgate() ? "кадровое гашение"
             : board_.vp037().hgate() ? "строчное гашение" : "видимая часть")
        .arg(board_.vp037().inActiveDisplay() ? " (037 занимает шину видеовыборкой)"
                                              : "")
        .arg(board_.smk512()
             ? QString("\n  СМК-512   режим %1 (код %2), страница %3 (код %4)%5")
                   .arg(QString::fromUtf8(bk::Smk512::modeName(board_.smk().mode())))
                   .arg(oct6(bk::Smk512::modeCode(board_.smk().mode())))
                   .arg(board_.smk().page())
                   .arg(oct6(bk::Smk512::pageCode(board_.smk().page())))
                   .arg(board_.smk().armed() ? ", строб взведён" : "")
             : QString())
    + (board_.bk11() ? QString("\n  БК-0011М  %1  (0177716 память=%2 лента=%3, 0177662=%4)")
                           .arg(QString::fromStdString(board_.bk11Summary()))
                           .arg(oct6(board_.memory().pageMap())).arg(oct6(board_.reg716tap()))
                           .arg(oct6(board_.reg662()))
                     : QString())
    + (board_.ay() ? QString("\n  AY-3-8910 %1").arg(QString::fromStdString(board_.aySummary())) : QString())
    + (board_.ay2Active() ? QString("\n  AY №2     %1").arg(QString::fromStdString(board_.aySummary(1))) : QString())
    + (board_.ay() && board_.ay2() ? QString("\n  2AY       выбор TurboSound: AY№%1").arg(board_.ayTurboChip() + 1) : QString())
    + (board_.portCovox() ? QString("\n  Covox     %1%2, %3")
                            .arg(board_.azbk() ? "легаси-Covox AZБК: " : "")
                            .arg(covoxModeName(board_.covoxMode(), board_.azbk()))
                            .arg(board_.covoxStereo()
                                     ? QString("стерео: левый %1, правый %2").arg(oct6(board_.covoxSample()), oct6(board_.covoxSampleR()))
                                     : QString("моно (в оба канала): отсчёт %1").arg(oct6(board_.covoxSample()))) : QString())
    + (board_.menestrel() ? menestrelState() : QString())
    + (board_.diskControllerOn() ? fddState() : QString())
    + (board_.ide().any() ? hddState() : QString())
    + ((board_.diskControllerOn() && args.value("fdd_log").toBool())
           ? fddLog(std::max(4, args.value("fdd_log_count").toInt(40))) : QString())
    + (board_.azbk() ? "\nКонтроллер AZБК:\n" + QString::fromStdString(board_.az().details()) : QString()));
}

QJsonObject McpServer::tool_bk_io_log(const QJsonObject& args) {
    if (args.contains("enable")) {
        const bool on = args.value("enable").toBool();
        uint16_t filt = 0;
        QString err;
        if (args.contains("addr") && !resolveAddr(args, "addr", filt, err)) return fail(err);
        const size_t cap = (size_t)std::max(16, args.value("cap").toInt(2048));
        if (on) board_.clearIoLog();
        board_.setIoLog(on, args.value("reads").toBool(false), cap, filt);
    }
    const std::map<uint16_t, const char*> nm = {
        {0177660, "kbd.status"}, {0177662, board_.bk11() ? "palette/screen" : "kbd.data"}, {0177664, "scroll"},
        {0177706, "timer.limit"}, {0177710, "timer.count"}, {0177712, "timer.csr"},
        {0177714, "port(джойстик)"}, {0177716, "system/speaker"}};
    const int count = args.value("count").toInt(60);
    const auto& log = board_.ioLog();
    QString out = QString("Обращения к В-В (%1 в буфере; чтения: %2%3):\n")
        .arg(log.size()).arg(board_.ioLogReads() ? "да" : "нет")
        .arg(board_.ioLogFilter() ? QString(", фильтр %1").arg(oct6(board_.ioLogFilter())) : QString());
    const int startIdx = std::max(0, (int)log.size() - count);
    for (int i = startIdx; i < (int)log.size(); ++i) {
        const auto& e = log[i];
        auto it = nm.find(e.addr);
        // Байтовая запись: настоящий адрес байта и сам байт («WB 177663 = 013»).
        const uint16_t shownAddr = static_cast<uint16_t>(e.addr | (e.isByte && e.odd ? 1 : 0));
        const QString shownVal = e.isByte ? QString("%1").arg(e.value & 0377, 3, 8, QChar('0')).rightJustified(6)
                                          : oct6(e.value);
        out += QString("  %1 %2 = %3   %4  стр %5:%6  PC=%7  %8\n")
                   .arg(e.isRead ? "R " : e.isByte ? "WB" : "W ").arg(oct6(shownAddr)).arg(shownVal)
                   .arg(it != nm.end() ? it->second : "", -16)
                   .arg(e.line, 3).arg(e.word, 2, 10, QChar('0')).arg(oct6(e.pc))
                   .arg(QString::fromStdString(bk::disasm(board_.memory(), e.pc).text));
    }
    if (log.empty())
        out += "  (буфер пуст — включите захват: {\"enable\":true}, при нужде "
               "{\"reads\":true,\"addr\":\"0177714\"}, затем прогоните и снимите дамп)\n";
    return textContent(out);
}

QJsonObject McpServer::tool_bk_joy_probe(const QJsonObject& args) {
    // Определить раскладку джойстика неизвестной игры эмпирически: для каждого
    // бита порта — чекпоинт, выставить бит, прогнать, снять ОЗУ, откатиться.
    // Меняющиеся ячейки и знак дельты выдают координату игрока (см. docs/joystick.md).
    const int nbits = std::clamp(args.value("bits").toInt(8), 1, 16);
    const int frames = std::clamp(args.value("frames").toInt(10), 1, 200);
    const int maxCells = std::clamp(args.value("max").toInt(8), 1, 64);
    uint16_t start = 0, end = 0037777;
    QString err;
    if (args.contains("start") && !resolveAddr(args, "start", start, err)) return fail(err);
    if (args.contains("end") && !resolveAddr(args, "end", end, err)) return fail(err);
    if (end <= start) return fail("end должен быть больше start");

    std::vector<uint8_t> checkpoint;
    board_.saveStateMem(checkpoint);
    const uint16_t joySaved = board_.joystick();

    // Опорный прогон без ввода — чтобы отсеять то, что меняется само по себе
    // (таймеры, анимация, счётчики кадров).
    auto snapshot = [&]() {
        std::vector<uint16_t> s;
        for (uint32_t a = start; a + 1 <= end; a += 2) s.push_back(board_.memory().peekWord((uint16_t)a));
        return s;
    };
    board_.setJoystick(0);
    runFrames(frames);
    const std::vector<uint16_t> base = snapshot();
    board_.loadStateMem(checkpoint);

    QString out = QString("Проба джойстика: %1 бит(ов) x %2 кадров, диапазон %3..%4.\n"
                          "Показаны слова, изменившиеся ИНАЧЕ, чем в прогоне без ввода.\n")
        .arg(nbits).arg(frames).arg(oct6(start)).arg(oct6(end));
    for (int b = 0; b < nbits; ++b) {
        const uint16_t bit = (uint16_t)(1u << b);
        board_.loadStateMem(checkpoint);
        board_.setJoystick(bit);
        runFrames(frames);
        const std::vector<uint16_t> cur = snapshot();
        QString line;
        int shown = 0;
        for (size_t i = 0; i < cur.size() && i < base.size(); ++i) {
            if (cur[i] == base[i]) continue;
            if (++shown > maxCells) { line += " …"; break; }
            const uint16_t addr = (uint16_t)(start + i * 2);
            line += QString(" %1:%2%3").arg(oct6(addr))
                        .arg((int16_t)(cur[i] - base[i]) >= 0 ? "+" : "")
                        .arg((int16_t)(cur[i] - base[i]));
        }
        out += QString("  бит%1 (%2):%3\n").arg(b, -2).arg(oct6(bit))
                   .arg(line.isEmpty() ? QString(" — ничего") : line);
    }
    board_.loadStateMem(checkpoint);
    board_.setJoystick(joySaved);
    out += "Состояние машины восстановлено. Малая ±дельта обычно = горизонталь, "
           "большая = вертикаль (шаг строки экрана).";
    return textContent(out);
}
