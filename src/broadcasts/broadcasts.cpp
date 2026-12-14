// Broadcasts (T17).
//
// The decoders and the free-function entry point. The endpoint definition is in
// `broadcasts_def.h`, because the facade's translation unit needs it too; the facade itself
// is in `broadcasts_facade.cpp`, because it is the part that names `Player` and so is the
// part that must not be linked by an adopter who does not use this module (D29).

#include <lootlocker/broadcasts.h>

#include "broadcasts_def.h"
#include "core/json.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace lootlocker {

// The decoders live in `lootlocker`, not `lootlocker::core`, because `DecodeJson` finds them
// by ADL (D27): a decoder in another namespace is not found, and the failure is a conversion
// error that names neither the type nor the missing function.

Result<Empty> from_json(const JsonValue& j, BroadcastLocalization& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "a broadcast language is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    Error error;
    if (!core::ReadRequiredString(j, "language_code", out.language_code, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    const JsonValue localizations = j["localizations"];

    // **Absent is an error, `null` is not.** The OAS marks `localizations` required, and the
    // backend always emits the key - so a response without it is a contract change rather
    // than an empty language. But the backend builds the slice by appending, so a language
    // with nothing in it marshals as `null` rather than `[]`, and failing that would reject a
    // legitimate response.
    if (localizations.GetKind() == JsonValue::Kind::Invalid) {
        return Result<Empty>::Fail(core::MissingField("localizations"));
    }
    if (localizations.GetKind() == JsonValue::Kind::Null) {
        return Result<Empty>::Ok(Empty());
    }
    if (localizations.GetKind() != JsonValue::Kind::Array) {
        return Result<Empty>::Fail(core::WrongFieldType("localizations", "array"));
    }

    for (std::size_t i = 0; i < localizations.Size(); ++i) {
        const JsonValue item = localizations.At(i);
        if (item.GetKind() != JsonValue::Kind::Object) {
            Error e;
            e.code    = ErrorCode::MalformedResponse;
            e.message = "a broadcast localization is not an object";
            return Result<Empty>::Fail(std::move(e));
        }

        std::string key;
        std::string value;
        if (!core::ReadRequiredString(item, "key", key, error) ||
            !core::ReadRequiredString(item, "value", value, error)) {
            return Result<Empty>::Fail(std::move(error));
        }

        // **Every key goes into `extra`, including the reserved ones.** The lift into the
        // named fields happens in `NormalizeResponse`, so the decoder has one job and the
        // ergonomic path cannot lose a key the raw map would have kept.
        out.extra[key] = value;
    }

    return Result<Empty>::Ok(Empty());
}

Result<Empty> from_json(const JsonValue& j, Broadcast& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "a broadcast is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    Error error;
    if (!core::ReadRequiredString(j, "id", out.id, error) ||
        !core::ReadRequiredString(j, "name", out.name, error) ||
        !core::ReadRequiredString(j, "game_name", out.game_name, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    const JsonValue languages = j["languages"];
    if (languages.GetKind() == JsonValue::Kind::Invalid) {
        return Result<Empty>::Fail(core::MissingField("languages"));
    }
    if (languages.GetKind() == JsonValue::Kind::Null) {
        return Result<Empty>::Ok(Empty());
    }
    if (languages.GetKind() != JsonValue::Kind::Array) {
        return Result<Empty>::Fail(core::WrongFieldType("languages", "array"));
    }

    out.languages.clear();
    out.languages.reserve(languages.Size());
    for (std::size_t i = 0; i < languages.Size(); ++i) {
        BroadcastLocalization localization;
        Result<Empty> decoded = from_json(languages.At(i), localization);
        if (!decoded.Ok()) {
            return decoded;
        }
        out.languages.push_back(std::move(localization));
    }

    // **`games` and `publication_settings` are decoded, not dropped.** The response carries
    // them, and ignoring them made the typed result silently lossy: an adopter inspecting a
    // broadcast could not tell whether it was live, scheduled or expired, or which games it
    // reached. Both are optional, because a response that omits them is a broadcast with no
    // publication data rather than a malformed one.
    const JsonValue games = j["games"];
    if (games.GetKind() != JsonValue::Kind::Invalid &&
        games.GetKind() != JsonValue::Kind::Null) {
        if (games.GetKind() != JsonValue::Kind::Array) {
            return Result<Empty>::Fail(core::WrongFieldType("games", "array"));
        }

        out.games.clear();
        out.games.reserve(games.Size());
        for (std::size_t i = 0; i < games.Size(); ++i) {
            BroadcastGame game;
            Result<Empty> decoded = from_json(games.At(i), game);
            if (!decoded.Ok()) {
                return decoded;
            }
            out.games.push_back(std::move(game));
        }
    }

    const JsonValue settings = j["publication_settings"];
    if (settings.GetKind() != JsonValue::Kind::Invalid &&
        settings.GetKind() != JsonValue::Kind::Null) {
        if (settings.GetKind() != JsonValue::Kind::Array) {
            return Result<Empty>::Fail(core::WrongFieldType("publication_settings", "array"));
        }

        out.publication_settings.clear();
        out.publication_settings.reserve(settings.Size());
        for (std::size_t i = 0; i < settings.Size(); ++i) {
            BroadcastPublicationSettings setting;
            Result<Empty> decoded = from_json(settings.At(i), setting);
            if (!decoded.Ok()) {
                return decoded;
            }
            out.publication_settings.push_back(std::move(setting));
        }
    }

    return Result<Empty>::Ok(Empty());
}

Result<Empty> from_json(const JsonValue& j, BroadcastGame& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "a broadcast game is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    Error error;
    if (!core::ReadRequiredUInt64(j, "id", out.id, error) ||
        !core::ReadRequiredString(j, "name", out.name, error)) {
        return Result<Empty>::Fail(std::move(error));
    }

    return Result<Empty>::Ok(Empty());
}

Result<Empty> from_json(const JsonValue& j, BroadcastPublicationSettings& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "a publication setting is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    Error error;
    // Optional: a broadcast with no start or no end is unbounded on that side, which is a
    // legitimate state rather than a malformed response.
    if (!core::ReadOptionalString(j, "start", out.start, error) ||
        !core::ReadOptionalString(j, "end", out.end, error) ||
        !core::ReadOptionalString(j, "tz", out.tz, error)) {
        return Result<Empty>::Fail(std::move(error));
    }
    return Result<Empty>::Ok(Empty());
}

} // namespace lootlocker

namespace lootlocker {
namespace core {

Result<Empty> from_json(const JsonValue& j, ListBroadcastsResponse& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "the broadcasts response is not an object";
        return Result<Empty>::Fail(std::move(e));
    }

    const JsonValue broadcasts = j["broadcasts"];

    // **Absent is an error, `null` is not.** The OAS marks `broadcasts` required and the
    // backend always emits the key, so a response without it is a contract change. But
    // `ListGameBroadcasts` returns a nil Go slice when the player matches nothing, which
    // marshals as `null` - so `{"broadcasts": null}` is the ordinary answer for a player with
    // no broadcasts, and treating it as malformed would fail the common case.
    if (broadcasts.GetKind() == JsonValue::Kind::Invalid) {
        return Result<Empty>::Fail(MissingField("broadcasts"));
    }
    if (broadcasts.GetKind() == JsonValue::Kind::Null) {
        return Result<Empty>::Ok(Empty());
    }
    if (broadcasts.GetKind() != JsonValue::Kind::Array) {
        return Result<Empty>::Fail(WrongFieldType("broadcasts", "array"));
    }

    out.broadcasts.clear();
    out.broadcasts.reserve(broadcasts.Size());
    for (std::size_t i = 0; i < broadcasts.Size(); ++i) {
        Broadcast broadcast;
        Result<Empty> decoded = from_json(broadcasts.At(i), broadcast);
        if (!decoded.Ok()) {
            return decoded;
        }
        out.broadcasts.push_back(std::move(broadcast));
    }

    return Result<Empty>::Ok(Empty());
}

} // namespace core
} // namespace lootlocker

namespace lootlocker {
namespace broadcasts {

RequestId List(Player& player, const ListOptions& opts, ListCallback on_done)
{
    // **A handle whose client is gone cannot send anything.** Checked rather than
    // dereferenced, because `Player` holds a raw pointer and a dead client is the one case
    // that would be a crash rather than an error.
    //
    // **This is one of the two places a callback fires inline, and it cannot be otherwise.**
    // D5 says callbacks fire from `Client::Update()`, but `IsValid()` is false precisely
    // because the client - and with it the executor - has been destroyed. There is no queue
    // left to deliver through, so delivering inline is the only way to tell the caller
    // anything at all. `auth::EndSession` has the same shape for the same reason.
    if (!player.IsValid()) {
        Error error;
        error.code    = ErrorCode::Cancelled;
        error.message = "the client this player belongs to is gone";
        on_done(Result<std::vector<Broadcast>>::Fail(std::move(error)));
        return RequestId();
    }

    // **Delegates to the facade rather than building the request itself.** The facade is the
    // primary surface (D29), so it owns the one implementation and the one place the ULID is
    // attached. A second copy here would be a second place to forget it.
    return player.GetBroadcastsFacade().List(opts, std::move(on_done));
}

RequestId List(Player& player, ListCallback on_done)
{
    return List(player, ListOptions(), std::move(on_done));
}

} // namespace broadcasts
} // namespace lootlocker
