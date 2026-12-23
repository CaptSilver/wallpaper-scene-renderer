#pragma once

// Quota helper for the SceneScript `localStorage` bridge in SceneBackend.cpp.
// Browsers throw QuotaExceededError once a single setItem exceeds ~1 MiB or
// the per-origin aggregate exceeds ~10 MiB; the WE plugin's bridge had no
// cap at all, so a runaway / hostile script could fill RAM and then write
// 100 GB of JSON to $XDG_CACHE_HOME/wallpaper-scene-renderer/.  Since the
// user's ~/.cache no-delete rule means manual `rm` is the only recovery,
// the unbounded write is weaponizable; this header centralizes the cap
// math + the cached serialized-byte counter that lets `lsSet` make a fast
// projected-size check.
//
// Header-only / inline so it adds no exported or undefined symbol to the
// plugin .so (per feedback_verify_plugin_so_link) and is unit-testable in
// isolation with only Qt6::Core types — no QJSEngine, no Vulkan, no
// SceneBackend link.  scenescript_tests links Qt6::Core + Qt6::Qml, which
// is sufficient for the per-value / per-scope contract pinned here; the
// production-wiring trip-throw + flush-on-first-write recovery are
// validated end-to-end via sceneviewer-script.

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QString>
#include <QtCore/qglobal.h>
#include <optional>

namespace wek::qml_helper
{

// Browser-parity caps.  Per-value matches Chrome/Firefox's "single setItem
// must be < ~1 MiB" limit; per-scope matches the documented per-origin
// 10 MiB quota.  Pre-load cap (2x scope) tolerates pre-existing slightly-
// oversized files written by pre-cap versions of this codebase — the empty
// load + flush-on-first-write recovers without manual rm.
inline constexpr qsizetype kMaxLsValueBytes   = 1 * 1024 * 1024;
inline constexpr qsizetype kMaxLsScopeBytes   = 10 * 1024 * 1024;
inline constexpr qsizetype kMaxLsPreloadBytes = 2 * kMaxLsScopeBytes;

// Serializing a stand-alone QJsonValue requires wrapping; the QJsonArray
// round-trip is the canonical idiom.  Same units as the on-disk flush
// (QJsonDocument(scope).toJson(Compact)) so projected aggregate compares
// apples-to-apples with kMaxLsScopeBytes.
inline qsizetype SerializedSize(const QJsonValue& v) {
    return QJsonDocument(QJsonArray { v }).toJson(QJsonDocument::Compact).size();
}

// Quota tracker for one localStorage scope (LOCATION_GLOBAL or
// LOCATION_SCREEN).  Owns a cached serialized-byte count that SceneObject
// keeps in step with every insert / remove / clear, so a set does not have
// to re-serialize the whole scope.  The serialized-bytes metric is
// QJsonDocument(QJsonObject).toJson(Compact).size() — same units as the
// on-disk flush via flushLocalStorage's writeAtomic, and the same units
// SerializedSize returns for a single proposed value.
//
// Caller-mutation contract: the helper does NOT touch the scope itself.
// The caller checks via Check(...), then on Ok calls OnInsert(...) and
// performs scope.insert(...).  OnInsert / OnRemove must run BEFORE the
// mutation: they read the entry being replaced or dropped out of the scope.
// Anything that changes the scope in bulk (the flush merge, a reload) calls
// Invalidate() instead.  This keeps the helper Qt-types-only (no friend
// declarations against SceneObject) and trivially testable.
class LocalStorageQuota {
public:
    enum class Result
    {
        Ok,
        ValueTooLarge,
        ScopeWouldOverflow
    };

    // Pre-check.  Serializes the proposed value, compares against per-
    // value cap, then compares projected new-scope-bytes against the
    // per-scope cap.  Caller is responsible for the actual QJsonObject
    // mutation on Ok; on reject, scope is unchanged (the helper never
    // mutates).  If the key already exists its old entry is not counted,
    // since the replace drops it.  `detail`, when given, receives the value
    // size on ValueTooLarge and the projected scope size on
    // ScopeWouldOverflow, for the caller's error message.
    Result Check(const QJsonObject& scope, const QString& key, const QJsonValue& value,
                 qsizetype* detail = nullptr) const {
        const qsizetype value_size = SerializedSize(value);
        if (value_size > kMaxLsValueBytes) {
            if (detail) *detail = value_size;
            return Result::ValueTooLarge;
        }
        const qsizetype projected =
            CachedBytes(scope) - EntryBytes(scope, key) + EntryBytes(key, value_size);
        if (projected > kMaxLsScopeBytes) {
            if (detail) *detail = projected;
            return Result::ScopeWouldOverflow;
        }
        return Result::Ok;
    }

    // Account for `scope[key] = value`; call before the insert.  A no-op
    // while the cache is empty, because the next read serializes the scope
    // as it is then.
    void OnInsert(const QJsonObject& scope, const QString& key, const QJsonValue& value) {
        if (! m_cached_bytes.has_value()) return;
        *m_cached_bytes += EntryBytes(key, SerializedSize(value)) - EntryBytes(scope, key);
    }

    // Account for dropping `key`; call before the remove.
    void OnRemove(const QJsonObject& scope, const QString& key) {
        if (! m_cached_bytes.has_value()) return;
        *m_cached_bytes -= EntryBytes(scope, key);
    }

    // The scope was emptied: "{}" is 2 bytes, no serialize needed.
    void ResetToEmpty() { m_cached_bytes = 2; }

    // Drop the cache after a change the deltas cannot describe; the next
    // read re-serializes the scope.
    void Invalidate() { m_cached_bytes.reset(); }

    // Read-through cache.  Serializes scope on miss.  const because the
    // cache is mutable — invalidation is intentional from the caller side.
    qsizetype CachedBytes(const QJsonObject& scope) const {
        if (! m_cached_bytes.has_value()) {
            m_cached_bytes = QJsonDocument(scope).toJson(QJsonDocument::Compact).size();
        }
        return *m_cached_bytes;
    }

    // Test introspection.
    static constexpr qsizetype CapValue() { return kMaxLsValueBytes; }
    static constexpr qsizetype CapScope() { return kMaxLsScopeBytes; }

private:
    // What one "<key>":<value>, entry costs in the serialized scope: the
    // quoted (and escaped) key, the colon, the value and the comma.  Both
    // SerializedSize results carry the two bytes of array brackets they were
    // measured inside, hence the -2.  The only drift against a real
    // serialize is the last entry having no comma, so the same figure used on
    // insert and remove keeps the cache within one byte of the truth even
    // when it was filled by a real serialize rather than by these deltas.
    static qsizetype EntryBytes(const QString& key, qsizetype value_size) {
        return SerializedSize(QJsonValue(key)) + value_size - 2;
    }
    static qsizetype EntryBytes(const QJsonObject& scope, const QString& key) {
        const auto it = scope.constFind(key);
        return it == scope.constEnd() ? 0 : EntryBytes(key, SerializedSize(it.value()));
    }

    mutable std::optional<qsizetype> m_cached_bytes;
};

} // namespace wek::qml_helper
