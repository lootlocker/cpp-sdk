#include <lootlocker/session.h>

#include <lootlocker/timezone.h>

#include "json.h"

namespace lootlocker {

Result<Empty> from_json(const JsonValue& j, Session& out)
{
    if (j.GetKind() != JsonValue::Kind::Object) {
        Error e;
        e.code    = ErrorCode::MalformedResponse;
        e.message = "the session response is not an object";
        return Result<Empty>::Fail(e);
    }

    Error error;

    // Required: without these the session is unusable or the player cannot be identified.
    if (!core::ReadRequiredString(j, "session_token", out.session_token, error) ||
        !core::ReadRequiredString(j, "player_identifier", out.player_identifier, error) ||
        !core::ReadRequiredString(j, "player_ulid", out.player_ulid, error) ||
        !core::ReadRequiredString(j, "public_uid", out.public_uid, error) ||
        !core::ReadRequiredUInt64(j, "player_id", out.player_id, error)) {
        return Result<Empty>::Fail(error);
    }

    // Optional: an absent name genuinely means "not set", and the API omits the rest on
    // some auth paths.
    if (!core::ReadOptionalString(j, "player_name", out.player_name, error) ||
        !core::ReadOptionalString(j, "refresh_token", out.refresh_token, error) ||
        !core::ReadOptionalBool(j, "seen_before", out.seen_before, error) ||
        !core::ReadOptionalBool(j, "check_grant_notifications", out.check_grant_notifications,
                                error)) {
        return Result<Empty>::Fail(error);
    }

    // **Parsed, not stored as a string.** Absent stays 0, which means "not set"; a present
    // value that is not an RFC3339 timestamp is a malformed response rather than a zero,
    // because silently turning it into 0 would make a corrupt field look like a player whose
    // account has no creation date.
    const JsonValue created_at = j["player_created_at"];
    if (created_at.GetKind() != JsonValue::Kind::Invalid &&
        created_at.GetKind() != JsonValue::Kind::Null) {
        if (created_at.GetKind() != JsonValue::Kind::String) {
            Error shape_error;
            shape_error.code    = ErrorCode::MalformedResponse;
            shape_error.message = "player_created_at is not a string";
            return Result<Empty>::Fail(std::move(shape_error));
        }

        std::int64_t parsed = 0;
        if (!TryParseRfc3339(created_at.AsString(), parsed)) {
            Error parse_error;
            parse_error.code    = ErrorCode::MalformedResponse;
            parse_error.message = "player_created_at is not an RFC3339 timestamp";
            return Result<Empty>::Fail(std::move(parse_error));
        }

        out.player_created_at = parsed;
    }

    return Result<Empty>::Ok(Empty());
}

} // namespace lootlocker
