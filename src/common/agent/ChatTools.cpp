#include "common/agent/ChatTools.h"

#include <algorithm>

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include "common/agent/ChatContext.h"
#include "common/agent/Databases.h"
#include "common/agent/IrcBridge.h"
#include "common/agent/Rooms.h"
#include "common/agent/DbContext.h"
#include "common/agent/HostMcp.h"
#include "common/agent/ModeState.h"
#include "common/agent/Subagents.h"
#include "common/config/RikuganConfig.h"
#include "common/security/Sanitize.h"
#include "common/util/Files.h"

namespace rk {

namespace {

}  // namespace

const char* memoryFileHeader() {
    return "# Rikugan Persistent Memory\n\n"
           "This file persists across sessions. "
           "The agent reads the first 200 lines into its system prompt.\n\n";
}

namespace {

ChatContext& chatOf(ToolCall& call) {
    if (!call.chat()) throw ToolError(QStringLiteral("this tool only runs inside a chat"));
    return *call.chat();
}

// NFKD -> ascii, lowercase, drop punctuation, spaces/hyphens -> "-"
QString slugify(const QString& text) {
    QString t = text.normalized(QString::NormalizationForm_KD);
    QString ascii;
    for (QChar c : t)
        if (c.unicode() < 128) ascii += c;
    ascii = ascii.toLower().trimmed();
    ascii.remove(QRegularExpression(QStringLiteral("[^\\w\\s-]")));
    ascii.replace(QRegularExpression(QStringLiteral("[-\\s]+")), QStringLiteral("-"));
    while (ascii.startsWith(QLatin1Char('-'))) ascii.remove(0, 1);
    while (ascii.endsWith(QLatin1Char('-'))) ascii.chop(1);
    return ascii.isEmpty() ? QStringLiteral("untitled") : ascii;
}

ToolResult askUser(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    if (!chat.ui) return ToolResult::error(QStringLiteral("Error: no user is attached to this chat."));
    QStringList options;
    for (const QJsonValue& v : call.array("options")) options << v.toString();
    const UserAnswer a = chat.ui->askUser(call.str("question"), options, call.token());
    if (a.cancelled) return ToolResult::error(QStringLiteral("The user did not answer."));
    return ToolResult::ok(QStringLiteral("User answered: %1").arg(a.text));
}

ToolResult saveMemory(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QString fact = sanitize::stripInjectionMarkers(call.str("fact"));
    const QString category = call.has("category") ? call.str("category") : QStringLiteral("general");
    if (fact.isEmpty()) return ToolResult::error(QStringLiteral("Error: 'fact' is required."));
    if (!chat.db || chat.db->host->databasePath().isEmpty())
        return ToolResult::error(QStringLiteral("Error: No IDB/BNDB path set; cannot determine where to save memory."));
    const QString path = chat.db->memoryPath();
    QFile f(path);
    const bool fresh = !QFileInfo::exists(path);
    if (!f.open(QIODevice::Append)) return ToolResult::error(QStringLiteral("Error writing RIKUGAN.md: %1").arg(f.errorString()));
    if (fresh) f.write(memoryFileHeader());
    f.write(QStringLiteral("- [%1] %2\n").arg(category, fact).toUtf8());
    return ToolResult::ok(QStringLiteral("Saved to RIKUGAN.md: [%1] %2").arg(category, fact));
}

ToolResult spawnSubagent(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QString task = call.str("task");
    if (task.isEmpty()) return ToolResult::error(QStringLiteral("Error: 'task' is required."));
    SubagentSpec spec;
    spec.task = task;
    spec.maxTurns = int(call.integer("max_turns"));
    const SubagentOutcome out = runSubagent(chat, spec, call.token());
    if (out.status == QLatin1String("error") && out.text.isEmpty())
        return ToolResult::error(QStringLiteral("Subagent error: %1").arg(out.error));
    ToolResult r = ToolResult::ok(sanitize::stripInjectionMarkers(out.text.isEmpty() ? QStringLiteral("(Subagent produced no output)") : out.text));
    r.details.insert(QStringLiteral("subagentId"), out.id);
    return r;
}

QString databaseLine(const DbContext& db, const QString& self) {
    const QString path = db.host->databasePath().isEmpty() ? db.host->inputPath() : db.host->databasePath();
    QString line = QStringLiteral("- %1  %2  (%3)").arg(db.dbId, QFileInfo(path).fileName(), path);
    // the address peer messages and rooms use (agent://<address>)
    if (irc::enabled()) line += QStringLiteral("  address %1").arg(irc::databaseAddress(db));
    if (db.dbId == self) line += QStringLiteral("  [this chat's database]");
    return sanitize::stripInjectionMarkers(line);
}

ToolResult listDatabases(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    QStringList lines{QStringLiteral("Open databases (id, file, path%1):").arg(irc::enabled() ? QStringLiteral(", address") : QString())};
    for (const auto& db : databases::all()) lines << databaseLine(*db, chat.dbId);
    const QList<irc::OtherDatabase> others = irc::otherDatabases();
    if (!others.isEmpty()) {
        lines << QStringLiteral("Open in other Rikugan apps on this machine (their chats answer agent://<address> and take part in "
                                "rooms; their analysis tools are not this chat's):");
        for (const irc::OtherDatabase& d : others)
            lines << sanitize::stripInjectionMarkers(QStringLiteral("- %1  (%2, in %3)  address %4").arg(QFileInfo(d.file).fileName(), d.file, d.host, d.address));
    }
    return ToolResult::ok(lines.join(QLatin1Char('\n')));
}

QString roomTime(qint64 ms) { return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm")); }

// "amber-fox (a.bndb, "Decrypt config")", and the app for a chat of another Rikugan: "teal-orca (b.exe in IDA Pro)"
QString memberLine(const RoomMember& m) {
    const QString host = irc::hostOf(m.db);
    const QString where = host.isEmpty() ? m.address : QStringLiteral("%1 in %2").arg(m.address, host);
    return m.title.isEmpty() ? QStringLiteral("%1 (%2)").arg(m.name, where) : QStringLiteral("%1 (%2, \"%3\")").arg(m.name, where, m.title);
}

// Runs `f` on the UI thread, where chats.json and the chats' handles live.
template <typename F>
auto onUiThread(ChatContext& chat, F&& f) {
    if (!chat.db) throw ToolError(QStringLiteral("this chat has no database"));
    return onMain(*chat.db->host, MainAccess::Read, std::forward<F>(f));
}

ToolResult listRooms(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    QStringList lines;
    const QList<RoomInfo> rooms = RoomStore::instance().rooms();
    if (rooms.isEmpty()) {
        lines << QStringLiteral("No rooms yet. create_room creates one with the chats you invite; write agent://#<room> creates one "
                                "with every chat.");
    } else {
        lines << QStringLiteral("Rooms, most recent first (read one with read_room; the user is in every room):");
        for (const RoomInfo& r : rooms) {
            QStringList members;
            for (const RoomMember& m : r.members) members << memberLine(m);
            QString line = QStringLiteral("- #%1  %2 message(s)  members: %3")
                               .arg(r.id)
                               .arg(r.messages)
                               .arg(members.isEmpty() ? QStringLiteral("only the user") : members.join(QStringLiteral(", ")));
            const QList<RoomMessage> last = RoomStore::instance().messages(r.id, 1);
            if (!last.isEmpty())
                line += QStringLiteral("\n  last, %1 from %2: %3")
                            .arg(roomTime(last.first().ts), last.first().from, last.first().body.section(QLatin1Char('\n'), 0, 0).left(160));
            lines << line;
        }
    }
    struct Here {
        QList<RoomMember> chats;
        QStringList addresses;
        QString self;
    };
    const Here here = onUiThread(chat, [&] {
        Here h;
        h.chats = irc::openChats();
        for (const auto& db : databases::all()) {
            const QString a = irc::databaseAddress(*db);
            if (db == chat.db) h.self = a;
            h.addresses << a;
        }
        return h;
    });
    lines << QString() << QStringLiteral("Chats of the open databases (invite them with create_room by chat id or handle; write "
                                         "agent://<handle> reaches one):");
    for (const RoomMember& c : here.chats) {
        const bool self = c.db == chat.dbId && c.chat == chat.chatId;
        lines << QStringLiteral("- %1  chat %2  %3  \"%4\"%5")
                     .arg(c.name.isEmpty() ? QStringLiteral("(no handle yet)") : c.name, c.chat, c.address,
                          c.title.isEmpty() ? QStringLiteral("Untitled") : c.title, self ? QStringLiteral("  [this chat]") : QString());
    }
    const QString handle = chat.handle();
    lines << QString()
          << QStringLiteral("This chat is %1 in database %2. Open databases (write agent://<address>): %3")
                 .arg(handle.isEmpty() ? QStringLiteral("not in a room yet (it gets a handle when it joins one)") : handle, here.self,
                      here.addresses.join(QStringLiteral(", ")));
    return ToolResult::ok(sanitize::stripInjectionMarkers(lines.join(QLatin1Char('\n'))));
}

ToolResult createRoom(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QString id = RoomStore::slug(call.str("name"));
    if (id.isEmpty()) throw ToolError(QStringLiteral("'name' needs letters or digits, e.g. loader-family"));
    QStringList invite;
    for (const QJsonValue& v : call.array("invite"))
        if (const QString s = v.toString().trimmed(); !s.isEmpty()) invite << s;
    const bool all = invite.isEmpty() || invite.contains(QStringLiteral("all"), Qt::CaseInsensitive);
    struct Picked {
        RoomMember me;
        QList<RoomMember> members;
        QStringList unknown;
    };
    const Picked picked = onUiThread(chat, [&] {
        Picked p;
        p.me = irc::memberOf(chat);
        QStringList matched;
        for (const RoomMember& c : irc::openChats()) {
            QString token;
            for (const QString& t : invite)
                if (t == c.chat || (!c.name.isEmpty() && t.compare(c.name, Qt::CaseInsensitive) == 0)) token = t;
            if (!token.isEmpty()) matched << token;
            if ((!all && token.isEmpty()) || c.sameChat(p.me)) continue;
            if (std::optional<RoomMember> m = irc::memberOf(c.db, c.chat)) p.members << *m;
        }
        for (const QString& t : invite)
            if (t.compare(QLatin1String("all"), Qt::CaseInsensitive) != 0 && !matched.contains(t) && t != chat.chatId &&
                t.compare(p.me.name, Qt::CaseInsensitive) != 0)
                p.unknown << t;
        return p;
    });
    if (!picked.unknown.isEmpty())
        return ToolResult::error(QStringLiteral("Error: no open chat has the id or handle %1. list_rooms lists the chats you can invite.")
                                     .arg(picked.unknown.join(QStringLiteral(", "))));
    RoomStore& store = RoomStore::instance();
    QString error;
    std::optional<RoomInfo> info = store.create(id, picked.me.name, QList<RoomMember>{picked.me} + picked.members, &error);
    const bool created = info.has_value();
    QStringList kept;  // chats the user removed from the room: only the user invites them again
    if (!info)
        if (const std::optional<RoomInfo> existing = store.room(id)) {
            if (existing->wasRemoved(picked.me.db, picked.me.chat))
                return ToolResult::error(QStringLiteral("Error: the user removed this chat from #%1; only the user can invite it again.").arg(id));
            QList<RoomMember> asked{picked.me};
            for (const RoomMember& m : picked.members) {
                if (existing->wasRemoved(m.db, m.chat)) kept << m.name;
                else asked << m;
            }
            info = store.invite(id, asked, &error);
        }
    if (!info) return ToolResult::error(QStringLiteral("Error: %1.").arg(error));
    QStringList lines{created ? QStringLiteral("Created #%1. Its members, who receive every post (write agent://#%1), and the user:").arg(id)
                              : QStringLiteral("#%1 exists; the chats are invited. Its members, who receive every post (write "
                                               "agent://#%1), and the user:")
                                    .arg(id)};
    for (const RoomMember& m : info->members)
        lines << QStringLiteral("- ") + memberLine(m) + (m.sameChat(picked.me) ? QStringLiteral("  [this chat]") : QString());
    if (!kept.isEmpty())
        lines << QStringLiteral("Not invited, the user removed them from #%1: %2.").arg(id, kept.join(QStringLiteral(", ")));
    return ToolResult::ok(sanitize::stripInjectionMarkers(lines.join(QLatin1Char('\n'))));
}

ToolResult readRoom(ToolCall& call) {
    const QString room = RoomStore::slug(call.str("room"));
    if (room.isEmpty()) throw ToolError(QStringLiteral("'room' is required, e.g. #loader-family (list_rooms lists them)"));
    const int limit = int(std::clamp<qint64>(call.integer("limit"), 1, 200));
    const QList<RoomMessage> all = RoomStore::instance().messages(room, 0);
    if (all.isEmpty()) return ToolResult::ok(QStringLiteral("#%1 has no messages (list_rooms lists the rooms).").arg(room));
    const qsizetype first = std::max<qsizetype>(0, all.size() - limit);
    QHash<QString, QString> authors;
    for (const RoomMessage& m : all) authors.insert(m.id, m.from);
    QStringList lines{QStringLiteral("#%1: %2 message(s), the last %3, oldest first:").arg(room).arg(all.size()).arg(all.size() - first)};
    for (qsizetype i = first; i < all.size(); ++i) {
        const RoomMessage& m = all[i];
        QString to = m.replyTo.isEmpty() ? QString() : QStringLiteral(" (answering %1)").arg(authors.value(m.replyTo, QStringLiteral("an earlier post")));
        if (m.type == QLatin1String("direct")) to = QStringLiteral(" (directly to %1)").arg(m.to);
        lines << QStringLiteral("[%1] %2%3: %4").arg(roomTime(m.ts), m.from == QLatin1String("you") ? QStringLiteral("user") : m.from, to, m.body);
    }
    return ToolResult::ok(sanitize::stripInjectionMarkers(lines.join(QLatin1Char('\n'))));
}

ToolResult openDatabase(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QString path = QFileInfo(expandHome(call.str("path").trimmed())).absoluteFilePath();
    if (call.str("path").trimmed().isEmpty()) return ToolResult::error(QStringLiteral("Error: 'path' is required."));
    if (auto open = databases::find(path))
        return ToolResult::ok(QStringLiteral("Already open:\n%1").arg(databaseLine(*open, chat.dbId)));
    if (!QFileInfo(path).isFile()) return ToolResult::error(QStringLiteral("Error: no such file: %1").arg(path));
    // the path comes from the model: the user says yes first
    if (!chat.ui) return ToolResult::error(QStringLiteral("Error: no user is attached to this chat to approve opening a file."));
    const QString open = QStringLiteral("Open it");
    const UserAnswer a = chat.ui->askUser(
        QStringLiteral("Rikugan wants to open %1 in a new tab. Reason: %2")
            .arg(path, call.str("reason").isEmpty() ? QStringLiteral("not given") : call.str("reason")),
        {open, QStringLiteral("Don't open")}, call.token());
    if (a.cancelled || a.text != open) return ToolResult::ok(QStringLiteral("The user declined to open %1.").arg(path));
    QString error;
    const auto db = databases::openTab(path, call.token(), &error);
    if (!db) return ToolResult::error(QStringLiteral("Error: could not open %1: %2").arg(path, error));
    return ToolResult::ok(QStringLiteral("Opened in a new tab (its analysis runs in the background; the user can chat "
                                         "there too):\n%1\nUse ask_database with this id to work on it.")
                              .arg(databaseLine(*db, chat.dbId)));
}

ToolResult askDatabase(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const auto db = databases::find(call.str("database"));
    if (!db) return ToolResult::error(QStringLiteral("Error: no open database '%1' (see list_databases).").arg(call.str("database")));
    if (db->dbId == chat.dbId) return ToolResult::error(QStringLiteral("Error: that is this chat's own database; use your tools directly."));
    const QString task = call.str("task");
    if (task.isEmpty()) return ToolResult::error(QStringLiteral("Error: 'task' is required."));
    SubagentSpec spec;
    spec.name = QStringLiteral("on %1").arg(QFileInfo(db->host->inputPath()).fileName());
    spec.task = task;
    spec.maxTurns = int(call.integer("max_turns"));
    spec.database = db;
    const SubagentOutcome out = runSubagent(chat, spec, call.token());
    if (out.status == QLatin1String("error") && out.text.isEmpty())
        return ToolResult::error(QStringLiteral("Subagent error: %1").arg(out.error));
    ToolResult r = ToolResult::ok(sanitize::stripInjectionMarkers(out.text.isEmpty() ? QStringLiteral("(Subagent produced no output)") : out.text));
    r.details.insert(QStringLiteral("subagentId"), out.id);
    return r;
}

std::optional<uint64_t> optionalAddress(ToolCall& call, const char* name) {
    if (!call.has(name)) return std::nullopt;
    const QJsonValue v = call.value(name);
    qint64 a = 0;
    if (v.isDouble()) return uint64_t(qint64(v.toDouble()));
    if (parsePythonInt(v.toVariant().toString(), &a)) return uint64_t(a);
    throw ToolError(QStringLiteral("'%1' is not an address: %2").arg(QLatin1String(name), v.toVariant().toString()));
}

// "- F-3 [verified 0.80] 0x401000 sub_401000: summary"
QString findingLine(const NotebookFinding& f) {
    QString where = f.address ? hex(*f.address) : QString();
    if (!f.functionName.isEmpty()) where += (where.isEmpty() ? QString() : QStringLiteral(" ")) + f.functionName;
    return QStringLiteral("- %1 [%2 %3] %4%5%6")
        .arg(f.id, f.status, QString::number(f.confidence, 'f', 2), where, where.isEmpty() ? QString() : QStringLiteral(": "),
             sanitize::stripInjectionMarkers(f.summary));
}

// The finding's card in the chat (TranscriptModel keeps it current from the notebook afterwards).
void showFinding(ChatContext& chat, const NotebookFinding& f) {
    if (!chat.ui) return;
    QJsonObject e = f.toJson();
    e.insert(QStringLiteral("type"), QStringLiteral("rikugan_finding"));
    chat.ui->postUiEvent(e);
}

ToolResult findingResult(const QString& text, const NotebookFinding& f) {
    ToolResult r = ToolResult::ok(text);
    r.details.insert(QStringLiteral("finding"), f.toJson());  // the card comes back on replay
    return r;
}

// The chat's database (every chat but a headless test context has one).
DbContext& dbOf(ChatContext& chat) {
    if (!chat.db) throw ToolError(QStringLiteral("this chat has no database"));
    return *chat.db;
}

// Records `f` and queues its verification. Returns what the agent is told.
QString recordFinding(ChatContext& chat, NotebookFinding f, NotebookFinding* out) {
    f.chatId = chat.chatId;
    bool merged = false;
    *out = dbOf(chat).notebook->record(f, &merged);
    const bool verify = RikuganConfig::instance().verifyFindings;
    if (verify) dbOf(chat).verifier->enqueue(out->id);
    showFinding(chat, *out);
    const QString state = verify ? QStringLiteral("draft; a verifier checks it against the binary next") : QStringLiteral("draft");
    return merged ? QStringLiteral("Updated %1, which this repeats (%2).").arg(out->id, state)
                  : QStringLiteral("Recorded %1 (%2).").arg(out->id, state);
}

// A running /explore, /modify or /research collects its findings for its summary and plan too. A finding's relevance
// there follows its confidence: the plan needs a hypothesis the agent is sure of (0.8 or more).
void addToMode(ChatContext& chat, const NotebookFinding& f) {
    if (!chat.mode || !chat.mode->cancelledNotice.isEmpty()) return;
    const QString relevance = f.confidence >= 0.8  ? QStringLiteral("high")
                              : f.confidence < 0.5 ? QStringLiteral("low")
                                                   : QStringLiteral("medium");
    chat.mode->addFinding(Finding{f.category, f.address, f.summary, f.evidence, relevance});
    if (f.category == QLatin1String("function_purpose") && f.address)
        chat.mode->addFunction(FunctionInfo{*f.address,
                                            f.functionName.isEmpty() ? QStringLiteral("sub_%1").arg(*f.address, 0, 16) : f.functionName,
                                            f.summary, relevance});
}

ToolResult recordFindingTool(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    NotebookFinding f;
    f.summary = call.str("summary").trimmed();
    if (f.summary.isEmpty()) {
        // say what arrived, so a model that put the fact elsewhere sees where
        QStringList sent;
        for (auto it = call.args().begin(); it != call.args().end(); ++it)
            if (it.key() != QLatin1String("summary") && !it.value().isNull() && it.value() != QJsonValue(QString()))
                sent << it.key();
        return ToolResult::error(
            QStringLiteral("Error: 'summary' is empty, so nothing was recorded. It is required: the finding itself, in one or "
                           "two sentences. You sent %1. Example: {\"summary\": \"decrypt_config RC4-decrypts the embedded "
                           "configuration with the 16-byte key at 0x40c000.\", \"category\": \"function_purpose\", "
                           "\"address\": 4201008, \"evidence\": \"0x401a52: rc4_init(&ctx, key_40c000, 16)\"}")
                .arg(sent.isEmpty() ? QStringLiteral("no other argument") : sent.join(QStringLiteral(", "))));
    }
    f.category = call.str("category");
    f.address = optionalAddress(call, "address");
    f.functionName = call.str("function_name").trimmed();
    f.evidence = call.str("evidence").trimmed();
    f.confidence = std::clamp(call.number("confidence"), 0.0, 1.0);
    NotebookFinding rec;
    const QString text = recordFinding(chat, f, &rec);
    addToMode(chat, f);
    return findingResult(text, rec);
}

ToolResult listFindings(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QList<NotebookFinding> all = dbOf(chat).notebook->list(call.str("status"), call.str("query"));
    if (all.isEmpty()) return ToolResult::ok(QStringLiteral("No findings match."));
    QStringList lines{QStringLiteral("Findings, newest first (id [status confidence] where: summary):")};
    for (const NotebookFinding& f : all) {
        lines << findingLine(f);
        if (f.status == QLatin1String("rejected") && !f.verdictReason.isEmpty())
            lines << QStringLiteral("  rejected because: ") + sanitize::stripInjectionMarkers(f.verdictReason);
    }
    return ToolResult::ok(lines.join(QLatin1Char('\n')));
}

ToolResult updateFinding(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    const QString id = call.str("id").trimmed();
    const bool retract = call.boolean("retract");
    const QString reason = call.str("reason").trimmed();
    const bool ok = dbOf(chat).notebook->update(id, [&](NotebookFinding& f) {
        if (retract) {
            f.status = QStringLiteral("rejected");
            f.verdictReason = QStringLiteral("Retracted by the agent") + (reason.isEmpty() ? QString() : QStringLiteral(": ") + reason);
            f.verdictModel.clear();
            return;
        }
        if (call.has("summary") && !call.str("summary").trimmed().isEmpty()) f.summary = call.str("summary").trimmed();
        if (call.has("evidence")) f.evidence = call.str("evidence").trimmed();
        if (call.has("confidence")) f.confidence = std::clamp(call.number("confidence"), 0.0, 1.0);
        f.status = QStringLiteral("draft");
        f.verdictReason.clear();
        f.verdictModel.clear();
        f.verdictConfidence = 0;
        f.verifiedAt = 0;
    });
    if (!ok) return ToolResult::error(QStringLiteral("Error: no finding '%1' (see list_findings).").arg(id));
    const NotebookFinding f = *dbOf(chat).notebook->get(id);
    if (!retract && RikuganConfig::instance().verifyFindings) dbOf(chat).verifier->enqueue(f.id);
    showFinding(chat, f);
    return findingResult(retract ? QStringLiteral("Retracted %1.").arg(f.id) : QStringLiteral("Updated %1 (draft again).").arg(f.id), f);
}

ToolResult submitVerdict(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    if (chat.verifyingFinding.isEmpty()) return ToolResult::error(QStringLiteral("Error: no finding is being verified here."));
    const QString verdict = call.str("verdict");
    const QString reason = sanitize::stripInjectionMarkers(call.str("reason").trimmed());
    if (reason.isEmpty()) return ToolResult::error(QStringLiteral("Error: give the reason, with what you saw in the binary."));
    const RikuganConfig& cfg = RikuganConfig::instance();
    const QString model = cfg.verifierModel.isEmpty() ? cfg.model : cfg.verifierModel;
    dbOf(chat).notebook->update(chat.verifyingFinding, [&](NotebookFinding& f) {
        f.status = verdict == QLatin1String("verified")   ? QStringLiteral("verified")
                   : verdict == QLatin1String("rejected") ? QStringLiteral("rejected")
                                                          : QStringLiteral("draft");
        f.verdictReason = reason;
        f.verdictModel = model;
        f.verdictConfidence = std::clamp(call.number("confidence"), 0.0, 1.0);
        f.verifiedAt = QDateTime::currentMSecsSinceEpoch();
    });
    return ToolResult::ok(QStringLiteral("Verdict recorded: %1.").arg(verdict));
}

// ---- artifacts ----

QString artifactLine(const SavedArtifact& a) {
    return QStringLiteral("- %1 [%2] %3 (%4, sha256 %5)%6")
        .arg(a.id, a.kind, a.name, humanSize(a.size), a.sha256.left(12),
             a.description.isEmpty() ? QString() : QStringLiteral(": ") + a.description);
}

// The bytes save_artifact stores: exactly one of content, from_file (inside the session's working directory) or
// from_address with length.
QByteArray artifactBytes(ToolCall& call, DbContext& db, std::optional<uint64_t>* address) {
    const int sources = int(call.has("content")) + int(call.has("from_file")) + int(call.has("from_address"));
    if (sources != 1) throw ToolError(QStringLiteral("give exactly one of content, from_file, or from_address with length"));
    if (call.has("content")) return call.str("content").toUtf8();
    if (call.has("from_file")) {
        // canonical paths on both sides: no ../ or symlink leads out of the working directory
        const QString scratch = QFileInfo(db.scratchDir()).canonicalFilePath();
        QString path = call.str("from_file");
        if (QFileInfo(path).isRelative()) path = db.scratchDir() + QLatin1Char('/') + path;
        const QFileInfo fi(path);
        const QString real = fi.canonicalFilePath();
        if (scratch.isEmpty() || real.isEmpty() || !fi.isFile())
            throw ToolError(QStringLiteral("no file %1").arg(call.str("from_file")));
        if (!real.startsWith(scratch + QLatin1Char('/')))
            throw ToolError(QStringLiteral("from_file must be inside the working directory %1").arg(db.scratchDir()));
        if (fi.size() > ArtifactStore::kMaxArtifact)
            throw ToolError(QStringLiteral("%1 is larger than the 64 MB an artifact may hold").arg(call.str("from_file")));
        bool ok = false;
        QByteArray data = readFile(real, &ok);
        if (!ok) throw ToolError(QStringLiteral("cannot read %1").arg(real));
        return data;
    }
    const uint64_t ea = call.address("from_address");
    if (!call.has("length")) throw ToolError(QStringLiteral("from_address needs length"));
    const qint64 length = call.integer("length");
    if (length <= 0 || length > ArtifactStore::kMaxArtifact)
        throw ToolError(QStringLiteral("length must be between 1 and %1 bytes").arg(ArtifactStore::kMaxArtifact));
    if (ea > UINT64_MAX - uint64_t(length)) throw ToolError(QStringLiteral("the range passes the end of the address space"));
    QByteArray data = db.host->readBytes(ea, size_t(length));
    if (data.size() != length)
        throw ToolError(QStringLiteral("read %1 of %2 bytes at %3: the range is not all in the database")
                            .arg(data.size()).arg(length).arg(hex(ea)));
    if (!*address) *address = ea;
    return data;
}

ToolResult saveArtifact(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    DbContext& db = dbOf(chat);
    SavedArtifact a;
    a.name = call.str("name").trimmed();
    a.kind = call.str("kind");
    a.description = call.str("description").trimmed();
    a.address = optionalAddress(call, "address");
    for (const QJsonValue& v : call.array("finding_ids")) a.findingIds << v.toString();
    a.chatId = chat.chatId;
    const QByteArray data = artifactBytes(call, db, &a.address);
    QString error;
    const std::optional<SavedArtifact> saved = db.artifactStore->save(a, data, &error);
    if (!saved) return ToolResult::error(QStringLiteral("Error: %1").arg(error));
    if (chat.ui) {
        QJsonObject e = saved->toJson();
        e.insert(QStringLiteral("type"), QStringLiteral("rikugan_artifact"));
        chat.ui->postUiEvent(e);
    }
    ToolResult r = ToolResult::ok(QStringLiteral("Saved artifact %1 %2 (%3, sha256 %4). The user sees it on the Artifacts page.")
                                      .arg(saved->id, saved->name, humanSize(saved->size), saved->sha256.left(12)));
    r.details.insert(QStringLiteral("artifact"), saved->toJson());
    return r;
}

ToolResult listArtifacts(ToolCall& call) {
    const QList<SavedArtifact> all = dbOf(chatOf(call)).artifactStore->list();
    if (all.isEmpty()) return ToolResult::ok(QStringLiteral("No artifacts saved for this database."));
    QStringList lines{QStringLiteral("Artifacts, newest first:")};
    for (const SavedArtifact& a : all) lines << artifactLine(a);
    return ToolResult::ok(lines.join(QLatin1Char('\n')));
}

ToolResult readArtifact(ToolCall& call) {
    const QString id = call.str("id").trimmed();
    const std::optional<SavedArtifact> a = dbOf(chatOf(call)).artifactStore->get(id);
    if (!a) return ToolResult::error(QStringLiteral("Error: no artifact '%1' (see list_artifacts).").arg(id));
    const qint64 offset = std::max<qint64>(0, call.integer("offset"));
    QFile f(a->file);
    if (!f.open(QIODevice::ReadOnly)) return ToolResult::error(QStringLiteral("Error: cannot read %1: %2").arg(a->file, f.errorString()));
    // a sample's bytes: a page at a time
    const QByteArray head = f.read(std::min<qint64>(f.size(), 1 << 20));
    if (SavedArtifact::looksBinary(head)) {
        constexpr qint64 kPage = 4096;
        if (offset >= f.size()) return ToolResult::ok(QStringLiteral("%1 has %2 bytes; offset %3 is past the end.").arg(a->id).arg(f.size()).arg(offset));
        if (!f.seek(offset)) return ToolResult::error(QStringLiteral("Error: cannot seek in %1").arg(a->file));
        const QByteArray page = f.read(kPage);
        const qint64 end = offset + page.size();
        return ToolResult::ok(QStringLiteral("%1 %2, bytes %3-%4 of %5%6:\n%7")
                                  .arg(a->id, a->name).arg(offset).arg(end - 1).arg(f.size())
                                  .arg(end < f.size() ? QStringLiteral(" (next: offset %1)").arg(end) : QString(), hexDump(page, offset)));
    }
    // text: lines (offset counts lines here)
    f.seek(0);
    const QStringList lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
    const qint64 limit = std::clamp<qint64>(call.integer("limit"), 1, 2000);
    if (offset >= lines.size()) return ToolResult::ok(QStringLiteral("%1 has %2 lines; offset %3 is past the end.").arg(a->id).arg(lines.size()).arg(offset));
    const qint64 end = std::min<qint64>(lines.size(), offset + limit);
    QStringList out;
    for (qint64 i = offset; i < end; ++i) out << QStringLiteral("%1\t%2").arg(i + 1).arg(lines.at(i));
    return ToolResult::ok(QStringLiteral("%1 %2, lines %3-%4 of %5%6:\n%7")
                              .arg(a->id, a->name).arg(offset + 1).arg(end).arg(lines.size())
                              .arg(end < lines.size() ? QStringLiteral(" (next: offset %1)").arg(end) : QString(), out.join(QLatin1Char('\n'))));
}

// /modify's record of each patch it applied: the save card lists them, Discard writes the original bytes back.
ToolResult recordPatch(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    if (!chat.mode) return ToolResult::error(QStringLiteral("Error: record_patch is only available during /modify."));
    if (!chat.mode->cancelledNotice.isEmpty()) return ToolResult::ok(chat.mode->cancelledNotice);
    const uint64_t ea = call.address("address");
    auto bytes = [&call](const char* name) {
        const QString given = call.str(name);
        QString s = given;
        s.remove(QLatin1Char(' '));
        const QByteArray b = QByteArray::fromHex(s.toLatin1());
        if (b.isEmpty() || b.toHex().size() != s.size())
            throw ToolError(QStringLiteral("'%1' is not hex bytes (e.g. \"74 05\"): %2").arg(QLatin1String(name), given));
        return b;
    };
    const QByteArray original = bytes("original_hex");
    const QByteArray patched = bytes("new_hex");
    const QString description = call.str("description").trimmed();
    if (description.isEmpty()) return ToolResult::error(QStringLiteral("Error: 'description' is empty. Say what the patch changes."));
    chat.mode->addPatch(PatchRecord{ea, original, patched, description, call.boolean("verified"), call.str("evidence").trimmed()});
    if (chat.ui)
        chat.ui->postUiEvent(QJsonObject{{"type", "rikugan_patch_applied"}, {"address", hex(ea)}, {"description", description},
                                         {"original_hex", QString::fromLatin1(original.toHex(' '))},
                                         {"new_hex", QString::fromLatin1(patched.toHex(' '))}});
    return ToolResult::ok(QStringLiteral("Patch recorded at %1: %2 -> %3.")
                              .arg(hex(ea), QString::fromLatin1(original.toHex(' ')), QString::fromLatin1(patched.toHex(' '))));
}

ToolResult researchNote(ToolCall& call) {
    ChatContext& chat = chatOf(call);
    if (chat.mode && !chat.mode->cancelledNotice.isEmpty()) return ToolResult::ok(chat.mode->cancelledNotice);
    if (!chat.mode || chat.mode->notesDir.isEmpty())
        return ToolResult::error(QStringLiteral("Error: research_note is only available during /research."));
    const QString content = call.str("content");
    if (content.isEmpty()) return ToolResult::error(QStringLiteral("Error: 'content' is required."));
    const QString genre = call.has("genre") ? call.str("genre") : QStringLiteral("general");
    const QString title = call.has("title") ? call.str("title") : QStringLiteral("untitled");
    QStringList related;
    for (const QJsonValue& v : call.array("related_notes")) related << v.toString();
    const QString slug = slugify(title);
    const QString path = chat.mode->notesDir + QLatin1Char('/') + slugify(genre) + QLatin1Char('/') + slug + QStringLiteral(".md");
    QString error;
    if (!writeFileAtomic(path, content.toUtf8(), 0, &error))
        return ToolResult::error(QStringLiteral("Error: cannot write %1: %2").arg(path, error));
    chat.mode->addNote(ResearchNote{genre, title, slug, path, related});
    if (chat.ui)
        chat.ui->postUiEvent(QJsonObject{{"type", "rikugan_research_note"}, {"genre", genre}, {"title", title}, {"path", path}});
    return ToolResult::ok(QStringLiteral("Note saved: %1").arg(path));
}

}  // namespace

void registerChatTools(ToolRegistry& r) {
    r.add(ToolSpec{
        "ask_user", "chat",
        "Ask the user a question and wait for their answer. Use this when you need clarification, confirmation, or a "
        "choice from the user before proceeding.",
        {ToolParam{"question", ToolParam::String, "The question to ask the user.", {}, {}, {}},
         ToolParam{"options", ToolParam::Array, "Optional list of choices for the user.", QJsonArray(), {}, QJsonObject{{"type", "string"}}}},
        Blocking | Exclusive, 20000, askUser});
    r.add(ToolSpec{
        "save_memory", "chat",
        "Save a fact to persistent memory (RIKUGAN.md). Use this to remember important findings across sessions: "
        "function purposes, naming conventions, architecture notes, or analysis results that would be useful in future "
        "sessions.",
        {ToolParam{"fact", ToolParam::String, "The fact or finding to remember.", {}, {}, {}},
         ToolParam{"category", ToolParam::String, "Category of the memory.", {},
                   {"function_purpose", "architecture", "naming_convention", "prior_analysis", "data_structure", "general"}, {}}},
        0, 20000, saveMemory});
    r.add(ToolSpec{
        "spawn_subagent", "chat",
        "Spawn an isolated subagent to handle a complex subtask. The subagent has its own context window and can use all "
        "available tools. It returns a concise summary of its findings. Use this to delegate research-heavy tasks (e.g. "
        "'analyze all functions referencing the score string') without filling your own context with raw tool output.",
        {ToolParam{"task", ToolParam::String, "The task for the subagent to perform.", {}, {}, {}},
         ToolParam{"max_turns", ToolParam::Integer, "Maximum turns for the subagent (default: 20).", 20, {}, {}}},
        Blocking, 20000, spawnSubagent});
    r.add(ToolSpec{
        "record_patch", "chat",
        "Record a patch you applied during /modify, after verifying it: the save step lists every recorded patch, and "
        "Discard writes their original bytes back. One call per patched address.",
        {ToolParam{"address", ToolParam::Integer, "Address of the patched bytes (hex or decimal).", {}, {}, {}},
         ToolParam{"original_hex", ToolParam::String, "The bytes before the patch, as hex, e.g. \"74 05\".", {}, {}, {}},
         ToolParam{"new_hex", ToolParam::String, "The bytes written, as hex, e.g. \"eb 05\".", {}, {}, {}},
         ToolParam{"description", ToolParam::String, "What the patch changes, e.g. \"jz -> jmp: the key check always passes\".", {}, {}, {}},
         ToolParam{"verified", ToolParam::Boolean, "True when re-decompiling showed the intended change.", false, {}, {}},
         ToolParam{"evidence", ToolParam::String, "What the re-decompilation shows.", QString(), {}, {}}},
        0, 20000, recordPatch});
    r.add(ToolSpec{
        "record_finding", "chat",
        "Record one fact you established about this binary in the database's findings notebook, where it persists across "
        "chats and a separate read-only agent checks it against the binary. Record conclusions worth keeping (what a "
        "function does, a structure's layout, a key, an IOC, a vulnerability), each tied to an address or a function, "
        "with the evidence you saw; during /explore, /modify and /research also your hypotheses about the user's goal. "
        "'summary' is required and holds the finding itself. One finding per call: call it in parallel for several. "
        "Example: {\"summary\": \"decrypt_config RC4-decrypts the embedded configuration with the 16-byte key at "
        "0x40c000.\", \"category\": \"function_purpose\", \"address\": 4201008, \"function_name\": \"decrypt_config\", "
        "\"evidence\": \"0x401a52: rc4_init(&ctx, key_40c000, 16)\", \"confidence\": 0.9}",
        {ToolParam{"summary", ToolParam::String, "Required, never empty: the finding itself, in one or two sentences.", {}, {}, {}},
         ToolParam{"category", ToolParam::String, "Kind of finding.", QStringLiteral("general"),
                   {"function_purpose", "data_structure", "constant", "hypothesis", "string_ref", "import_usage", "vulnerability",
                    "ioc", "behavior", "general"},
                   {}},
         ToolParam{"address", ToolParam::Integer, "Address it is about (hex or decimal).", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"function_name", ToolParam::String, "Function it is about.", QString(), {}, {}},
         ToolParam{"evidence", ToolParam::String,
                   "What shows it: a decompiled line, a cross-reference, a constant, with addresses.", QString(), {}, {}},
         ToolParam{"confidence", ToolParam::Number, "Your confidence, 0 to 1; 0.8 or more when you are sure.", 0.6, {}, {}}},
        0, 20000, recordFindingTool});
    r.add(ToolSpec{
        "list_findings", "chat",
        "List the database's findings notebook, newest first, with each finding's id, status (draft, verifying, "
        "verified, rejected) and confidence. Read it before recording, to update a finding instead of repeating it.",
        {ToolParam{"status", ToolParam::String, "Only this status.", QString(), {"draft", "verifying", "verified", "rejected"}, {}},
         ToolParam{"query", ToolParam::String, "Only findings matching this text (summary, function, address, evidence).", QString(), {}, {}}},
        0, 20000, listFindings});
    r.add(ToolSpec{
        "update_finding", "chat",
        "Correct a finding in the notebook (it becomes a draft and is checked again), or retract one that turned out "
        "wrong.",
        {ToolParam{"id", ToolParam::String, "Finding id, e.g. F-3.", {}, {}, {}},
         ToolParam{"summary", ToolParam::String, "New summary.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"evidence", ToolParam::String, "New evidence.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"confidence", ToolParam::Number, "New confidence, 0 to 1.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"retract", ToolParam::Boolean, "Mark it wrong instead.", false, {}, {}},
         ToolParam{"reason", ToolParam::String, "Why it is retracted.", QString(), {}, {}}},
        0, 20000, updateFinding});
    r.add(ToolSpec{
        "submit_verdict", "chat",
        "Give your verdict on the finding you were asked to check. verified: the binary shows it. rejected: the binary "
        "contradicts it. uncertain: you could not settle it. Call it once, at the end.",
        {ToolParam{"verdict", ToolParam::String, "Your verdict.", {}, {"verified", "rejected", "uncertain"}, {}},
         ToolParam{"reason", ToolParam::String, "What you saw in the binary, with addresses.", {}, {}, {}},
         ToolParam{"confidence", ToolParam::Number, "Confidence in the verdict, 0 to 1.", 0.7, {}, {}}},
        0, 20000, submitVerdict});
    r.add(ToolSpec{
        "save_artifact", "chat",
        "Save something you produced for the user as an artifact of this database: a report, a YARA rule, a script, an "
        "extracted configuration, or bytes carved from the binary. The user opens, copies and exports it from the "
        "Artifacts page. Give exactly one source: content (text you wrote), from_file (a file in your working "
        "directory), or from_address with length (bytes of the database).",
        {ToolParam{"name", ToolParam::String, "File name with its extension, e.g. config_decrypt.py or shadowloader.yar.", {}, {}, {}},
         ToolParam{"kind", ToolParam::String, "What it is.", QStringLiteral("other"), {"report", "yara", "script", "config", "payload", "other"}, {}},
         ToolParam{"content", ToolParam::String, "The text to save.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"from_file", ToolParam::String, "A file in your working directory to save.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"from_address", ToolParam::Integer, "Start of the bytes to carve (hex or decimal).", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"length", ToolParam::Integer, "Number of bytes to carve from from_address.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"description", ToolParam::String, "One line about it.", QString(), {}, {}},
         ToolParam{"address", ToolParam::Integer, "Address it relates to.", QJsonValue(QJsonValue::Null), {}, {}},
         ToolParam{"finding_ids", ToolParam::Array, "Findings it supports, e.g. [\"F-3\"].", QJsonArray(), {}, QJsonObject{{"type", "string"}}}},
        0, 60000, saveArtifact});
    r.add(ToolSpec{
        "list_artifacts", "chat", "List this database's saved artifacts, newest first, with id, kind, size and sha256.", {}, 0,
        20000, listArtifacts});
    r.add(ToolSpec{
        "read_artifact", "chat",
        "Read a saved artifact: text a page of lines at a time, bytes as a hex dump 4 KB at a time.",
        {ToolParam{"id", ToolParam::String, "Artifact id, e.g. A-2.", {}, {}, {}},
         ToolParam{"offset", ToolParam::Integer, "First line (text) or byte (binary), from 0.", 0, {}, {}},
         ToolParam{"limit", ToolParam::Integer, "Lines to read (text).", 200, {}, {}}},
        0, 20000, readArtifact});
    r.add(ToolSpec{
        "research_note", "chat",
        "Write an Obsidian-compatible markdown research note to the notes/ folder. Use this to document findings during "
        "research mode. Notes should include [[wiki-links]] to cross-reference other notes, mermaid diagrams for call "
        "flows, and tables for function/address listings. Write notes progressively as you discover things — don't wait "
        "until the end.",
        {ToolParam{"genre", ToolParam::String,
                   "Folder category for the note: networking, crypto, initialization, data-structures, persistence, "
                   "anti-analysis, command-and-control, general, etc.",
                   {}, {}, {}},
         ToolParam{"title", ToolParam::String, "Note title (becomes the filename slug).", {}, {}, {}},
         ToolParam{"content", ToolParam::String,
                   "Full markdown body with Obsidian conventions: [[wiki-links]], #tags, mermaid diagrams, tables. Include "
                   "addresses, decompiled snippets, and evidence.",
                   {}, {}, {}},
         ToolParam{"related_notes", ToolParam::Array, "Titles of other notes to cross-link via [[wiki-links]].", QJsonArray(), {},
                   QJsonObject{{"type", "string"}}}},
        0, 20000, researchNote});
    r.add(ToolSpec{
        "list_rooms", "chat",
        "List the rooms shared by the chats of the databases open here (agent://#<room>), with their members by handle and "
        "each room's last message, every chat you can invite or message (chat id, handle, title, database), and the "
        "addresses of the open databases. history:// and read agent:// do not show rooms.",
        {}, 0, 20000, listRooms});
    r.add(ToolSpec{
        "create_room", "chat",
        "Create a room with the chats you invite (or invite them into a room that exists). You and the user are always "
        "in it; every post in it reaches each member chat. Returns the members with their handles.",
        {ToolParam{"name", ToolParam::String, "The room's name, e.g. loader-family.", {}, {}, {}},
         ToolParam{"invite", ToolParam::Array, "Chat ids or handles from list_rooms, or [\"all\"] for every chat of the open databases.",
                   QJsonArray{QStringLiteral("all")}, {}, QJsonObject{{"type", "string"}}}},
        0, 20000, createRoom});
    r.add(ToolSpec{
        "read_room", "chat",
        "Read a room's messages, oldest first: who wrote what and which post an answer answers. Post with write "
        "agent://#<room>.",
        {ToolParam{"room", ToolParam::String, "The room, e.g. #loader-family.", {}, {}, {}},
         ToolParam{"limit", ToolParam::Integer, "How many of the latest messages (default 30, at most 200).", 30, {}, {}}},
        0, 20000, readRoom});
    r.add(ToolSpec{
        "list_databases", "chat",
        "List the databases open in this host: this chat's own and the other tabs (the ones opened with open_database "
        "too). Each has an id for ask_database.",
        {}, 0, 20000, listDatabases});
    r.add(ToolSpec{
        "open_database", "chat",
        "Open a file on disk (a binary or a .bndb) in a new tab of the host's window, a view the user sees and can chat "
        "in, to compare it with this one or study it on its own. Returns once the tab shows; its analysis goes on in the "
        "background. This chat's database is not touched. The user approves first. Returns the database id; then use "
        "ask_database. Prefer this over loading files with execute_python.",
        {ToolParam{"path", ToolParam::String, "Absolute path of the file to open.", {}, {}, {}},
         ToolParam{"reason", ToolParam::String, "Why you need it (shown to the user).", QString(), {}, {}}},
        Blocking | Exclusive, 20000, openDatabase});
    r.add(ToolSpec{
        "ask_database", "chat",
        "Give a task to a subagent that works on another open database (see list_databases) with that database's own "
        "analysis tools, read-only, and returns its findings. Use it to compare versions, look up a function in a "
        "library, or check how another binary uses a structure.",
        {ToolParam{"database", ToolParam::String, "Database id (or file path) from list_databases.", {}, {}, {}},
         ToolParam{"task", ToolParam::String, "What to find out there, with the names and addresses that matter.", {}, {}, {}},
         ToolParam{"max_turns", ToolParam::Integer, "Maximum turns for the subagent (default: 20).", 20, {}, {}}},
        Blocking, 20000, askDatabase});
}

bool chatToolVisible(const ChatContext& chat, const QString& name) {
    // the host's MCP tools, once the user turned them on for this database, stand in for Rikugan's analysis tools:
    // one tool set per request, not two
    const HostMcp& mcp = HostMcp::instance();
    const bool hostMcp = chat.db && chat.db->hostMcp.load() && mcp.toolCount() > 0;
    if (mcp.owns(name)) return hostMcp && mcp.offers(name);
    if (hostMcp) {
        const ToolSpec* spec = chat.registry ? chat.registry->find(name) : nullptr;
        if (spec && spec->category != QLatin1String("chat")) return false;
    }
    if (name == QLatin1String("spawn_subagent")) return chat.depth == 0;
    // a host that opens a second database (Binary Ninja); a subagent on another database does not branch further
    if (name == QLatin1String("open_database") || name == QLatin1String("ask_database")) return chat.depth == 0 && databases::canOpenTab();
    // rooms and the databases they reach: this host's and the other Rikugan processes' on this machine
    if (name == QLatin1String("list_databases") || name == QLatin1String("list_rooms") || name == QLatin1String("read_room") ||
        name == QLatin1String("create_room"))
        return chat.depth == 0 && irc::enabled();
    if (name == QLatin1String("record_patch") || name == QLatin1String("research_note")) return chat.toolShown(name);
    // the verifier judges one finding and changes nothing else; only it gives a verdict
    if (name == QLatin1String("submit_verdict")) return !chat.verifyingFinding.isEmpty();
    if (name == QLatin1String("record_finding") || name == QLatin1String("update_finding") || name == QLatin1String("save_artifact"))
        return chat.verifyingFinding.isEmpty();
    return true;
}

}  // namespace rk

namespace rk {

QJsonArray chatHostTools(const ChatContext& chat) {
    const auto specs = chat.registry->visible(chat.profile, chat.host->hasDecompiler(),
                                              [&](const QString& n) { return chatToolVisible(chat, n); });
    QJsonArray tools = ToolRegistry::hostToolsJson(specs);
    // a chat that sees the host's other databases may read them with its read-only tools
    if (chat.depth != 0 || !databases::canOpenTab()) return tools;
    for (qsizetype i = 0; i < tools.size() && i < qsizetype(specs.size()); ++i) {
        if (!databases::readableFromAnother(*specs[size_t(i)])) continue;
        QJsonObject tool = tools[i].toObject();
        QJsonObject schema = tool.value(QStringLiteral("parameters")).toObject();
        QJsonObject props = schema.value(QStringLiteral("properties")).toObject();
        props.insert(QStringLiteral("database_id"),
                     QJsonObject{{"type", "string"},
                                 {"description", "Another open database to run this on (an id from list_databases); "
                                                 "omit for this chat's database."}});
        schema.insert(QStringLiteral("properties"), props);
        tool.insert(QStringLiteral("parameters"), schema);
        tools[i] = tool;
    }
    return tools;
}

}  // namespace rk
