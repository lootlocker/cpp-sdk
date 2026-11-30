#include "player_store.h"

#include <lootlocker/json_builder.h>
#include <lootlocker/json_value.h>

#include "json.h"

#include <algorithm>
#include <map>
#include <utility>

namespace lootlocker {
namespace core {

namespace {

// The metadata record: the saved ULIDs, in order, plus a format version.
//
// **One key holding one JSON document**, not a delimited string. A delimiter has to be
// chosen to be impossible in the values, and `FileStateWriter` sanitises newlines - which is
// how the first attempt at this silently flattened two players into one entry.
const char* const kMetadataKey = "players";

// The format version. Present so a future layout change can be migrated rather than guessed
// at; the flat-key layout had nowhere to record one, which is why the legacy key had to be
// deleted and hoped about.
constexpr int kFormatVersion = 1;

// One key per player, holding that player's record as a JSON document.
//
// **One write per player, not twelve.** The flat-key layout made a separate `SetString` call
// per field, and `FileStateWriter` rewrites the whole file on every write - so saving one
// player was twelve full rewrites and a crash between any two left a half-written record.
std::string PlayerKey(const std::string& ulid)
{
    return "player_" + ulid;
}

} // namespace

} // namespace core

// In `lootlocker`, not `lootlocker::core`, because `session.h` declares it there and
// `JsonBuilder::Set` finds it by ADL.
void to_json(JsonBuilder& b, const Session& s)
{
    b.Set("session_token", s.session_token);
    b.Set("player_identifier", s.player_identifier);
    b.Set("player_ulid", s.player_ulid);
    b.Set("public_uid", s.public_uid);
    b.Set("player_name", s.player_name);
    b.Set("player_id", s.player_id);
    b.Set("player_created_at", s.player_created_at);
    b.Set("seen_before", s.seen_before);
    b.Set("check_grant_notifications", s.check_grant_notifications);
}

namespace core {
namespace {

// The record as one document. `version` is written so a future reader can tell what it is
// looking at.
void to_json(JsonBuilder& b, const PlayerRecord& r)
{
    b.Set("version", kFormatVersion);
    b.Set("player_ulid", r.player_ulid);
    b.Set("guest_identifier", r.guest_identifier);
    b.Set("white_label_email", r.white_label_email);
    b.Set("white_label_token", r.white_label_token);

    if (r.session.has_value()) {
        b.Set("session", *r.session);
    }
}

// Reads a record back. Returns false when the document is not a record this version
// understands, so a corrupt or future-version entry is skipped rather than half-loaded.
bool FromJson(const JsonValue& j, PlayerRecord& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        return false;
    }

    const JsonValue version = j["version"];
    if (!version.IsInteger() || version.AsInt64() != kFormatVersion) {
        return false;
    }

    Error error;
    if (!ReadRequiredString(j, "player_ulid", out.player_ulid, error)) {
        return false;
    }
    if (!ReadOptionalString(j, "guest_identifier", out.guest_identifier, error) ||
        !ReadOptionalString(j, "white_label_email", out.white_label_email, error) ||
        !ReadOptionalString(j, "white_label_token", out.white_label_token, error)) {
        return false;
    }

    const JsonValue session = j["session"];
    if (session.GetKind() == JsonValue::Kind::Object) {
        Session s;
        if (!ReadRequiredString(session, "session_token", s.session_token, error) ||
            !ReadOptionalString(session, "player_identifier", s.player_identifier, error) ||
            !ReadOptionalString(session, "player_ulid", s.player_ulid, error) ||
            !ReadOptionalString(session, "public_uid", s.public_uid, error) ||
            !ReadOptionalString(session, "player_name", s.player_name, error) ||
            !ReadOptionalString(session, "player_created_at", s.player_created_at, error) ||
            !ReadOptionalBool(session, "seen_before", s.seen_before, error) ||
            !ReadOptionalBool(session, "check_grant_notifications",
                              s.check_grant_notifications, error)) {
            return false;
        }

        const JsonValue player_id = session["player_id"];
        if (player_id.IsUnsigned()) {
            s.player_id = player_id.AsUInt64();
        }

        out.session = s;
    }

    return true;
}

} // namespace

struct PlayerStore::Impl {
    std::weak_ptr<IStateWriter> writer;

    // Insertion-ordered, because `ListPlayers` promises the order they were first saved and
    // a `std::map` would reorder them.
    std::vector<std::string>            order;
    std::map<std::string, PlayerRecord> records;

    bool restored = false;

    std::shared_ptr<IStateWriter> Writer() const { return writer.lock(); }

    void WriteMetadata()
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        JsonBuilder b;
        b.Set("version", kFormatVersion);
        b.SetStringArray("players", order);
        w->SetString(kMetadataKey, b.ToJson());
    }

    void ReadMetadata()
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        std::string text;
        if (!w->GetString(kMetadataKey, text)) {
            return;
        }

        Result<JsonValue> parsed = ParseJson(text);
        if (!parsed.Ok()) {
            return;
        }

        const JsonValue root = parsed.Value();
        if (root.GetKind() != JsonValue::Kind::Object) {
            return;
        }

        const JsonValue version = root["version"];
        if (!version.IsInteger() || version.AsInt64() != kFormatVersion) {
            return;
        }

        const JsonValue players = root["players"];
        if (players.GetKind() != JsonValue::Kind::Array) {
            return;
        }

        for (std::size_t i = 0; i < players.Size(); ++i) {
            const JsonValue item = players.At(i);
            if (item.GetKind() != JsonValue::Kind::String) {
                continue;
            }
            const std::string ulid = item.AsString();
            if (std::find(order.begin(), order.end(), ulid) == order.end()) {
                order.push_back(ulid);
            }
        }
    }

    void LoadRecord(const std::string& ulid)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        std::string text;
        if (!w->GetString(PlayerKey(ulid), text)) {
            return;
        }

        Result<JsonValue> parsed = ParseJson(text);
        if (!parsed.Ok()) {
            return;
        }

        PlayerRecord record;
        if (!FromJson(parsed.Value(), record)) {
            return;
        }

        // The key is authoritative for which player this is, so a record whose own ULID
        // disagrees is still filed under its key rather than silently moving.
        record.player_ulid = ulid;
        records[ulid] = record;
    }

    void WriteRecord(const PlayerRecord& record)
    {
        std::shared_ptr<IStateWriter> w = Writer();
        if (!w) {
            return;
        }

        JsonBuilder b;
        to_json(b, record);
        w->SetString(PlayerKey(record.player_ulid), b.ToJson());
    }
};

PlayerStore::PlayerStore(std::weak_ptr<IStateWriter> writer) : m_impl(new Impl())
{
    m_impl->writer = std::move(writer);
}

PlayerStore::~PlayerStore() = default;

void PlayerStore::Restore()
{
    if (m_impl->restored) {
        return;
    }
    m_impl->restored = true;

    m_impl->ReadMetadata();

    for (const std::string& ulid : m_impl->order) {
        m_impl->LoadRecord(ulid);
    }

    // The legacy flat key is deleted rather than honoured. There are no users yet, so there
    // is no migration to write - but a stale file must not resurrect a dead account.
    if (std::shared_ptr<IStateWriter> w = m_impl->Writer()) {
        w->Erase("guest_identifier");
    }
}

std::vector<std::string> PlayerStore::ListPlayers() const
{
    return m_impl->order;
}

const PlayerRecord* PlayerStore::Find(const std::string& player_ulid) const
{
    const std::map<std::string, PlayerRecord>::const_iterator it =
        m_impl->records.find(player_ulid);
    return it == m_impl->records.end() ? nullptr : &it->second;
}

void PlayerStore::Save(const PlayerRecord& record)
{
    // An empty ULID is a legal key: `Client::SetSession` stores a session that has no ULID
    // under one, rather than silently dropping it. A real player's ULID is never empty, so
    // there is no collision.
    const bool is_new =
        std::find(m_impl->order.begin(), m_impl->order.end(), record.player_ulid) ==
        m_impl->order.end();

    if (is_new) {
        m_impl->order.push_back(record.player_ulid);
        // The metadata record goes first, so a crash between the two leaves a discoverable
        // player with no data rather than data with no discoverable player.
        m_impl->WriteMetadata();
    }

    m_impl->records[record.player_ulid] = record;
    m_impl->WriteRecord(record);
}

void PlayerStore::ClearSession(const std::string& player_ulid)
{
    const std::map<std::string, PlayerRecord>::iterator it = m_impl->records.find(player_ulid);
    if (it == m_impl->records.end()) {
        return;
    }

    it->second.session.reset();

    // The whole record is rewritten without the session, so the file never holds a session
    // with an empty token.
    m_impl->WriteRecord(it->second);
}

void PlayerStore::Erase(const std::string& player_ulid)
{
    m_impl->records.erase(player_ulid);

    const std::vector<std::string>::iterator it =
        std::find(m_impl->order.begin(), m_impl->order.end(), player_ulid);
    if (it != m_impl->order.end()) {
        m_impl->order.erase(it);
        m_impl->WriteMetadata();
    }

    if (std::shared_ptr<IStateWriter> w = m_impl->Writer()) {
        w->Erase(PlayerKey(player_ulid));
    }
}

std::string PlayerStore::SessionToken(const std::string& player_ulid) const
{
    const PlayerRecord* record = Find(player_ulid);
    if (record == nullptr || !record->session.has_value()) {
        return std::string();
    }
    return record->session->session_token;
}

} // namespace core
} // namespace lootlocker
