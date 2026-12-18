#pragma once

// Single source of truth for normalizing modern-JS syntax that Wallpaper Engine
// scripts use but Qt's QJSEngine (the V4 interpreter behind SceneScript) does
// not accept, so the script can compile after the ES-module strip in
// stripESModuleSyntax().
//
// Why this exists (optional catch binding):
//   ES2019 made the catch parameter optional:
//       try { risky(); } catch { fallback(); }
//   QJSEngine/V4 still requires the binding and reports a *SyntaxError* on the
//   bare `catch {`.  We confirmed this empirically against the live engine:
//       JSFEAT optcatch=N(SyntaxError: Parse error) | nullish=Y | optchain=Y
//   A SyntaxError fails the *entire* script compile — not just the catch — so a
//   single `catch {` anywhere kills the whole property script.  Real-world hit:
//   the widely-reused "Gariam" parenting system (workshop 2686493967, embedded
//   in e.g. 2992803622) has two `catch {` clauses; its 791-line script never
//   compiled, breaking parent/child layout (visibility, origin, scale, color)
//   for every layer it drives.  This pattern is common across WE scripts, so the
//   fix is general, not per-wallpaper (per feedback_no_haphazard_patches).
//
// The transform inserts an unused, uniquely-named binding:
//       } catch {        ->  } catch (__wecatch) {
// It is anchored on the preceding `}` of the try/catch (and a `)` for the
// `} catch {` that follows a `catch (e) {}`-less guard is impossible — catch
// always follows a block).  Anchoring on `}` means a stray `catch {` inside a
// string or comment is never rewritten (a bare `catch {` there would need a
// preceding `}` *and* `catch` *and* `{` with only whitespace between, which does
// not occur in author string data); `catch (e) {` is left untouched because the
// `(` breaks the `catch\s*\{` match.  Each catch clause has its own scope, so
// reusing one binding name across nested/sibling catches only shadows, never
// collides.
//
// Header-only / inline so it adds no exported or undefined symbol to the plugin
// .so (per feedback_verify_plugin_so_link) and is unit-testable in isolation
// with only QString (Qt6::Core) — no QJSEngine, no Vulkan.

#include <QtCore/QRegularExpression>
#include <QtCore/QString>
#include <QtCore/QStringList>

namespace wek::qml_helper
{

// Rewrite ES2019 optional catch bindings (`} catch {`) into the parameterized
// form QJSEngine accepts (`} catch (__wecatch) {`).  No-op for scripts that
// already bind the error (`catch (e) {`) or have no try/catch.
inline void normalizeOptionalCatchBinding(QString& src) {
    // `}` (end of try/preceding block) + optional ws + `catch` + optional ws +
    // `{`.  The `\s*` spans newlines, covering `}\n  catch\n{`.
    static const QRegularExpression re(QStringLiteral("\\}\\s*catch\\s*\\{"));
    src.replace(re, QStringLiteral("} catch (__wecatch) {"));
}

// Remove the last trailing `}` (skipping trailing whitespace) from `src`.
// Returns true iff a brace was removed.
//
// This is a *compile-failure fallback*, not an unconditional transform.  Some
// WE scripts have a stray trailing `}` (net brace depth -1) that WE's engine
// tolerates but our IIFE wrapper does not — the unmatched `}` closes the
// wrapper function early and the trailing `return {...}` becomes a parse error,
// failing the whole compile.  Real-world hit: the Gariam parenting system
// (workshop 2686493967, embedded in 2992803622) ends with `}}`.
//
// The caller strips a trailing brace and recompiles ONLY after a compile has
// already failed (see SceneBackend.cpp), so a well-formed script — which always
// compiles first try — is never touched and cannot regress.  Acting only on the
// trailing edge (not an interior brace) keeps it from corrupting valid code.
inline bool dropOneTrailingBrace(QString& src) {
    int i = src.size() - 1;
    while (i >= 0 && src[i].isSpace()) --i;
    if (i < 0 || src[i] != QLatin1Char('}')) return false;
    src.remove(i, 1);
    return true;
}

// Most stray trailing braces a script gets stripped before we give up on it.
inline constexpr int kMaxTrailingBraceRetries = 3;

// Compile `src` through `compile(src, stop)`; while the result is an error,
// drop one trailing brace and compile again, up to kMaxTrailingBraceRetries
// times. `compile` sets `stop` when a retry is pointless (the watchdog
// interrupted a runaway: stripping a brace won't make it terminate).
// `dropped` receives the number of braces removed. Returns the last result.
template<class Compile>
auto compileDroppingTrailingBraces(QString& src, Compile&& compile, int& dropped) {
    bool stop   = false;
    auto result = compile(src, stop);
    dropped     = 0;
    while (result.isError() && ! stop && dropped < kMaxTrailingBraceRetries) {
        if (! dropOneTrailingBrace(src)) break;
        ++dropped;
        result = compile(src, stop);
    }
    return result;
}

namespace detail
{

inline bool isIdentChar(QChar c) { return c.isLetterOrNumber() || c == '_' || c == '$'; }

// WE scripts import these three names; each is a global in the script engine,
// so an import binds names to that global instead of loading anything.
inline bool isKnownScriptModule(const QString& m) {
    return m == QLatin1String("WEMath") || m == QLatin1String("WEVector") ||
           m == QLatin1String("WEColor");
}

struct ImportParse {
    int     end { -1 }; // one past the declaration (and its `;`), -1 on failure
    QString replacement;
};

// Parses what follows the `import` keyword.  Handles the forms WE scripts use:
//   import 'M'            import X from 'M'        import * as X from 'M'
//   import {a, b as c} from 'M'      import X, {a} from 'M'      import X, * as Y from 'M'
// Returns end == -1 for anything else (dynamic import(), a property named
// import, ...) so the caller leaves the text alone.
inline ImportParse parseImportDeclaration(const QString& src, int pos) {
    const int n      = src.size();
    auto      skipWs = [&](int& i) {
        while (i < n && src[i].isSpace()) ++i;
    };
    auto readIdent = [&](int& i) {
        const int b = i;
        while (i < n && isIdentChar(src[i])) ++i;
        return src.mid(b, i - b);
    };
    auto readString = [&](int& i, QString& out) {
        if (i >= n || (src[i] != '\'' && src[i] != '"')) return false;
        const QChar q = src[i++];
        const int   b = i;
        while (i < n && src[i] != q && src[i] != '\n') ++i;
        if (i >= n || src[i] != q) return false;
        out = src.mid(b, i - b);
        ++i;
        return true;
    };

    ImportParse r;
    int         i = pos;
    skipWs(i);
    QString module;
    // (local name, imported member); empty member = the module object itself.
    QList<QPair<QString, QString>> bindings;

    if (i < n && (src[i] == '\'' || src[i] == '"')) {
        if (! readString(i, module)) return r;
    } else {
        bool needFrom = false;
        if (i < n && isIdentChar(src[i])) {
            const QString def = readIdent(i);
            if (def.isEmpty() || def == QLatin1String("from")) return r;
            bindings.append({ def, QString() });
            needFrom = true;
            skipWs(i);
            if (i < n && src[i] == ',') {
                ++i;
                skipWs(i);
            }
        }
        if (i < n && src[i] == '*') {
            ++i;
            skipWs(i);
            if (readIdent(i) != QLatin1String("as")) return r;
            skipWs(i);
            const QString ns = readIdent(i);
            if (ns.isEmpty()) return r;
            bindings.append({ ns, QString() });
            needFrom = true;
        } else if (i < n && src[i] == '{') {
            ++i;
            for (;;) {
                skipWs(i);
                if (i < n && src[i] == '}') {
                    ++i;
                    break;
                }
                const QString member = readIdent(i);
                if (member.isEmpty()) return r;
                QString local = member;
                skipWs(i);
                const int save = i;
                if (readIdent(i) == QLatin1String("as")) {
                    skipWs(i);
                    local = readIdent(i);
                    if (local.isEmpty()) return r;
                } else {
                    i = save;
                }
                bindings.append({ local, member });
                skipWs(i);
                if (i < n && src[i] == ',') ++i;
            }
            needFrom = true;
        }
        if (! needFrom) return r;
        skipWs(i);
        if (readIdent(i) != QLatin1String("from")) return r;
        skipWs(i);
        if (! readString(i, module)) return r;
    }

    // Swallow one trailing `;` so the rewrite does not leave an empty statement.
    {
        int j = i;
        while (j < n && (src[j] == ' ' || src[j] == '\t')) ++j;
        if (j < n && src[j] == ';') i = j + 1;
    }

    const bool  known = isKnownScriptModule(module);
    QStringList decls;
    for (const auto& [local, member] : bindings) {
        // `var WEMath = WEMath` inside a function hoists the local and reads
        // undefined, and the global is already visible under that name.
        if (local == module) continue;
        QString expr = QStringLiteral("undefined");
        if (known || ! member.isEmpty()) {
            // Guarded: a host that has not installed the module global still
            // loads the script, and only a script that uses the alias fails.
            const QString ref =
                known ? QStringLiteral("(typeof %1 !== 'undefined' ? %1 : {})").arg(module)
                      : QStringLiteral("{}");
            // A named import falls back to an engine global of the same name:
            // Vec2/Vec3/Vec4 are globals, not WEMath members, and the `var`
            // below would otherwise hide them behind an undefined local.  The
            // global object is fetched via Function() so strict mode and the
            // hoisted local cannot get in the way.  A value that is just
            // Object.prototype's (toString, constructor) is inherited, not
            // exported, so it does not count as found.
            expr = member.isEmpty()
                       ? ref
                       : QStringLiteral(
                             "(function(m, g){ var k = '%1', p = Object.prototype;"
                             " function has(o){ return o[k] !== undefined && o[k] !== p[k]; }"
                             " return has(m) ? m[k] : (has(g) ? g[k] : undefined); })"
                             "(%2, Function('return this')())")
                             .arg(member, ref);
        }
        decls << local + QStringLiteral(" = ") + expr;
    }
    if (! decls.isEmpty())
        r.replacement =
            QStringLiteral("var ") + decls.join(QStringLiteral(", ")) + QLatin1Char(';');
    // Keep line numbers stable for error messages.
    r.replacement += QString(src.mid(pos, i - pos).count(QLatin1Char('\n')), QLatin1Char('\n'));
    r.end = i;
    return r;
}

} // namespace detail

// Rewrite ES `import` declarations into `var` bindings of the module globals
// the script engine already provides (WEMath, WEVector, WEColor).
//
// An import is recognised wherever a statement starts: at the start of the
// input, after `;` or `}`, or after a newline.  Obfuscated scripts are a
// single line, so the import sits mid-line (`...;'use strict';import*as a
// from'WEMath';...`) with no whitespace around `*`, and a line-anchored strip
// leaves it behind; inside the script's wrapper function it is then a
// SyntaxError that drops the whole script.  Strings, template literals,
// comments and regex literals are skipped, so text that merely contains the
// word import is untouched.
inline void normalizeEsImports(QString& src) {
    if (! src.contains(QLatin1String("import"))) return;
    const int n = src.size();
    QString   out;
    out.reserve(n);

    bool regexOk  = true; // a `/` here starts a regex literal, not a division
    bool boundary = true; // at the start of a statement
    int  i        = 0;
    while (i < n) {
        const QChar c = src[i];
        if (c.isSpace()) {
            if (c == '\n') boundary = true;
            out += c;
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') out += src[i++];
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            const int e   = src.indexOf(QLatin1String("*/"), i + 2);
            const int end = e < 0 ? n : e + 2;
            if (src.mid(i, end - i).contains(QLatin1Char('\n'))) boundary = true;
            out += src.mid(i, end - i);
            i = end;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            int j = i + 1;
            while (j < n && src[j] != c) {
                if (src[j] == '\\')
                    ++j;
                else if (c != '`' && src[j] == '\n')
                    break;
                ++j;
            }
            j = qMin(j + 1, n);
            out += src.mid(i, j - i);
            i        = j;
            regexOk  = false;
            boundary = false;
            continue;
        }
        if (c == '/' && regexOk) {
            int  j       = i + 1;
            bool inClass = false;
            while (j < n && src[j] != '\n') {
                if (src[j] == '\\')
                    ++j;
                else if (src[j] == '[')
                    inClass = true;
                else if (src[j] == ']')
                    inClass = false;
                else if (src[j] == '/' && ! inClass)
                    break;
                ++j;
            }
            j = qMin(j + 1, n);
            out += src.mid(i, j - i);
            i        = j;
            regexOk  = false;
            boundary = false;
            continue;
        }
        if (detail::isIdentChar(c) || c == '\\') {
            int j = i;
            while (j < n && detail::isIdentChar(src[j])) ++j;
            if (j == i) ++j;
            const QString word = src.mid(i, j - i);
            if (boundary && word == QLatin1String("import")) {
                const detail::ImportParse p = detail::parseImportDeclaration(src, j);
                if (p.end >= 0) {
                    out += p.replacement;
                    i        = p.end;
                    regexOk  = true;
                    boundary = true;
                    continue;
                }
            }
            out += word;
            i                                    = j;
            boundary                             = false;
            static const QStringList kRegexAfter = { "return", "typeof", "case", "do",
                                                     "else",   "in",     "of",   "void",
                                                     "delete", "throw",  "new",  "instanceof" };
            regexOk                              = kRegexAfter.contains(word);
            continue;
        }
        out += c;
        ++i;
        boundary = (c == ';' || c == '}');
        regexOk  = QStringLiteral("(,=:[!&|?{};+-*%<>~^").contains(c);
    }
    src = out;
}

} // namespace wek::qml_helper
