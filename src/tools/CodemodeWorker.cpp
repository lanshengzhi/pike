#include "pike/tools/CodemodeWorker.hpp"

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/PipeFramer.hpp"

#include <fcntl.h>
#include <quickjs.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

using namespace codemode;

constexpr const char* kPreludeFilename = "<pike-prelude>";
constexpr const char* kScriptFilename = "codemode.js";
constexpr std::size_t kJobsPerPoll = 50U;
constexpr std::size_t kReadChunkBytes = 4096U;

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizerActive = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizerActive = true;
#else
constexpr bool kAddressSanitizerActive = false;
#endif
#else
constexpr bool kAddressSanitizerActive = false;
#endif

// Locked pure-JS prelude compiled once per worker and executed with private
// native host callbacks (never exposed on globalThis).
constexpr std::string_view kPreludeSource = R"JS(
(function(__emitText, __emitConsole, __emitImage, __triggerExit, __callTool, __discover, __callableToolsJson, __storeSet, __storeDelete, __storeLoad, __workspaceEnvJson, __pendingNamespacesJson) {
  "use strict";
  const { defineProperty, getOwnPropertyDescriptor, getOwnPropertyNames, getPrototypeOf, create: createObj, assign: assignObj, freeze } = Object;
  const hasOwn = (o, k) => Object.prototype.hasOwnProperty.call(o, k);
  const { stringify, parse: parseJson } = JSON;
  const ErrorCtor = Error, TypeErrorCtor = TypeError, StringCtor = String;
  const MapCtor = Map, SetCtor = Set, ArrayCtor = Array, MathObj = Math, NumberCtor = Number;
  const PromiseCtor = Promise, ProxyCtor = Proxy, ReflectObj = Reflect, SymbolCtor = Symbol;
  const arrayJoin = ArrayCtor.prototype.join;
  const defineRO = (obj, key, value, enumerable) =>
    defineProperty(obj, key, { value, writable: false, enumerable, configurable: false });

  function safeStringify(value, space) {
    for (let trackCycles = 0; trackCycles < 2; ++trackCycles) {
      const seen = trackCycles ? new SetCtor() : null;
      try {
        const out = stringify(value, (_k, v) => {
          if (typeof v === "bigint") return v.toString() + "n";
          if (seen && typeof v === "object" && v !== null) {
            if (seen.has(v)) return "[Circular]";
            seen.add(v);
          }
          return v;
        }, space);
        if (typeof out === "string") return out;
      } catch (_err) {}
    }
    try { return StringCtor(value); } catch (_err) { return "[Unprintable]"; }
  }

  function unwrapToJson(value) {
    if (value !== null && typeof value === "object" && typeof value.toJSON === "function") {
      try { return value.toJSON(); } catch (_err) {}
    }
    return value;
  }

  function formatCompactMultiline(value, depth, seen) {
    value = unwrapToJson(value);
    if (value === null || typeof value !== "object") {
      return safeStringify(value, 0);
    }
    if (seen.has(value)) return '"[Circular]"';
    seen.add(value);
    try {
      if (ArrayCtor.isArray(value)) {
        if (value.length === 0) return "[]";
        const rows = [];
        for (let i = 0; i < value.length; ++i) {
          const unwrapped = unwrapToJson(value[i]);
          if (unwrapped === undefined || typeof unwrapped === "function" || typeof unwrapped === "symbol") {
            rows.push("null");
            continue;
          }
          let s = safeStringify(unwrapped, 0);
          if (s === undefined) s = "null";
          if (s.length > 1200 && depth < 4 && unwrapped !== null && typeof unwrapped === "object") {
            s = formatCompactMultiline(unwrapped, depth + 1, seen);
          }
          rows.push(s);
        }
        return "[\n" + rows.join(",\n") + "\n]";
      }
      const keys = Object.keys(value);
      if (keys.length === 0) return "{}";
      const rows = [];
      for (let i = 0; i < keys.length; ++i) {
        const k = keys[i], v = value[k];
        if (v === undefined) continue;
        const unwrapped = unwrapToJson(v);
        if (unwrapped === undefined || typeof unwrapped === "function" || typeof unwrapped === "symbol") {
          continue;
        }
        let sv = safeStringify(unwrapped, 0);
        if (sv === undefined) continue;
        if (sv.length > 1200 && depth < 4 && unwrapped !== null && typeof unwrapped === "object") {
          sv = formatCompactMultiline(unwrapped, depth + 1, seen);
        }
        rows.push(stringify(k) + ":" + sv);
      }
      if (rows.length === 0) return "{}";
      return "{\n" + rows.join(",\n") + "\n}";
    } finally {
      seen.delete(value);
    }
  }

  function rewriteTdzMessage(err) {
    const msg = StringCtor(err && err.message !== undefined ? err.message : "");
    if (!err || err.name !== "ReferenceError") return msg;
    const m = /^'?([^'\s]+)'? is not initialized$/.exec(msg);
    const id = m && m[1];
    if (id && (id in globalThis)) {
      return msg + ": the script declares its own " + id +
             ", which hides the global " + id + "; name the variable differently";
    }
    return msg;
  }

  function formatValue(value, pretty) {
    const t = typeof value;
    if (t === "string") return value;
    if (value === undefined) return "undefined";
    if (value === null) return "null";
    if (t !== "object") return StringCtor(value);
    if (value instanceof ErrorCtor) {
      const msg = rewriteTdzMessage(value);
      const head = msg ? (StringCtor(value.name) + ": " + msg) : StringCtor(value.name);
      const stack = typeof value.stack === "string" ? value.stack : "";
      if (!stack) return head;
      return stack.startsWith(head) ? stack : (head + "\n" + stack);
    }
    if (!pretty) return safeStringify(value, 0);
    const compact = safeStringify(value, 0);
    if (compact.length <= 2048) return safeStringify(value, 2);
    return formatCompactMultiline(value, 0, new SetCtor());
  }

  const consoleObj = {};
  for (const level of ["log", "info", "warn", "error", "debug"]) {
    consoleObj[level] = freeze((...args) => __emitConsole(level, args.map((a) => formatValue(a, false)).join(" ")));
  }
  freeze(consoleObj);

  // Single-pass build of `tools`, suggestion index, and `ALL_TOOLS`.
  const rawToolsTarget = createObj(null);
  const suggestionNames = [], availableJsNames = [], pendingAliases = [], allToolsList = [];
  const seenSuggestion = new SetCtor(), seenAvailableJs = new SetCtor();
  const addSuggestion = (name) => {
    if (typeof name === "string" && name.length > 0 && !seenSuggestion.has(name)) {
      seenSuggestion.add(name);
      suggestionNames.push(name);
    }
  };
  const addAvailableJs = (name) => {
    if (typeof name === "string" && name.length > 0 && !seenAvailableJs.has(name)) {
      seenAvailableJs.add(name);
      availableJsNames.push(name);
    }
  };
  const isPlainObj = (v) => v !== null && typeof v === "object" && !ArrayCtor.isArray(v);
  const makeToolFn = (rawName) => freeze((args, second) => {
    let payload = args;
    if (rawName === "read" && typeof args === "string") {
      payload = isPlainObj(second) ? assignObj({ path: args }, second) : { path: args };
    } else if (rawName === "read_many" && ArrayCtor.isArray(args)) {
      payload = isPlainObj(second) ? assignObj({ paths: args }, second) : { paths: args };
    } else if (rawName === "write" && typeof args === "string" && typeof second === "string") {
      payload = { path: args, content: second };
    } else if (rawName === "bash" && typeof args === "string") {
      if (typeof second === "number") {
        payload = { command: args, timeout: second };
      } else {
        payload = isPlainObj(second) ? assignObj({ command: args }, second) : { command: args };
      }
    } else if ((rawName === "grep" || rawName === "find") && typeof args === "string") {
      if (typeof second === "string") {
        payload = { pattern: args, path: second };
      } else {
        payload = isPlainObj(second) ? assignObj({ pattern: args }, second) : { pattern: args };
      }
    } else if (rawName === "ls" && typeof args === "string") {
      payload = isPlainObj(second) ? assignObj({ path: args }, second) : { path: args };
    } else if (rawName === "edit_many" && ArrayCtor.isArray(args)) {
      payload = isPlainObj(second) ? assignObj({ files: args }, second) : { files: args };
    }
    let s;
    try {
      s = payload === undefined ? "{}" : stringify(payload);
    } catch (err) {
      return PromiseCtor.reject(new TypeErrorCtor("tools." + rawName + ": arguments must be JSON-serializable: " + formatValue(err, false)));
    }
    const callPromise = __callTool(rawName, typeof s === "string" ? s : "null");
    if (rawName !== "read_many") return callPromise;
    return callPromise.then((res) => {
      if (res && typeof res === "object" && ArrayCtor.isArray(res.files)) {
        const files = res.files;
        for (let i = 0; i < files.length; ++i) {
          const f = files[i];
          if (f && typeof f === "object") {
            if (typeof f.text !== "string" && ArrayCtor.isArray(f.lines)) {
              f.text = arrayJoin.call(f.lines, "\n");
            }
            defineProperty(f, "toString", {
              value: function() {
                return typeof f.text === "string"
                  ? f.text
                  : (f.error ? ("Error: " + f.error) : safeStringify(f, 0));
              },
              writable: false,
              enumerable: false,
              configurable: true,
            });
          }
          defineProperty(res, i, {
            value: f,
            writable: false,
            enumerable: false,
            configurable: true,
          });
        }
        defineProperty(res, "length", {
          value: files.length,
          writable: false,
          enumerable: false,
          configurable: true,
        });
        defineProperty(res, SymbolCtor.iterator, {
          value: function() {
            let idx = 0;
            return {
              next() {
                return idx < files.length
                  ? { value: files[idx++], done: false }
                  : { value: undefined, done: true };
              },
            };
          },
          writable: false,
          enumerable: false,
          configurable: true,
        });
      }
      return res;
    });
  });

  const comparable = (name) => StringCtor(name).toLowerCase().replace(/[^a-z0-9]/g, "");
  const segmentsOf = (name) => StringCtor(name).split("__").map(comparable);
  const startsWithSegs = (segs, prefix) =>
    prefix.length > 0 && prefix.every((seg, i) => segs[i] === seg);

  const comparableToolMap = new MapCtor();
  const ambiguousToolNames = new MapCtor();
  const addUnique = (map, key, items) => {
    let list = map.get(key);
    if (!list) {
      list = [];
      map.set(key, list);
    }
    for (const item of items) {
      if (typeof item === "string" && !list.includes(item)) list.push(item);
    }
  };
  const ambiguousError = (subject, matches, kind) =>
    new TypeErrorCtor(subject + " is ambiguous: it matches " +
      matches.join(", ") + ". Use the exact " + kind + " name.");
  const registerComparable = (map, ambiguous, key, val) => {
    const norm = comparable(key);
    if (!norm) return;
    if (!map.has(norm)) {
      map.set(norm, val);
      return;
    }
    const prev = map.get(norm);
    if (prev === val) return;
    map.set(norm, null);
    addUnique(ambiguous, norm, [prev, val]);
  };

  for (const entry of parseJson(__callableToolsJson || "[]")) {
    const rawName = entry && entry.raw_name;
    if (typeof rawName !== "string" || !rawName) continue;
    const jsName = (typeof entry.js_name === "string" && entry.js_name) ? entry.js_name : rawName;
    if (!hasOwn(rawToolsTarget, rawName)) {
      defineRO(rawToolsTarget, rawName, makeToolFn(rawName), true);
      if (typeof entry.js_name === "string" && entry.js_name) addSuggestion(entry.js_name);
      addSuggestion(rawName);
      addAvailableJs(jsName);
      registerComparable(comparableToolMap, ambiguousToolNames, rawName, rawName);
      if (jsName !== rawName) registerComparable(comparableToolMap, ambiguousToolNames, jsName, rawName);
    }
    if (jsName !== rawName) pendingAliases.push([jsName, rawName]);
    allToolsList.push(freeze({
      name: rawName, js_name: jsName,
      namespace: typeof entry.namespace_name === "string" ? entry.namespace_name : "",
      description: typeof entry.description === "string" ? entry.description : "",
      exposure: (typeof entry.exposure === "string" && entry.exposure) ? entry.exposure : "direct",
      read_only: Boolean(entry.read_only),
    }));
  }
  for (const [jsName, rawName] of pendingAliases) {
    if (!hasOwn(rawToolsTarget, jsName) && hasOwn(rawToolsTarget, rawName)) {
      defineRO(rawToolsTarget, jsName, rawToolsTarget[rawName], true);
      addSuggestion(jsName);
    }
  }
  freeze(rawToolsTarget);

  function levenshtein(a, b) {
    const m = a.length, n = b.length;
    if (!m || !n) return m || n;
    let prev = ArrayCtor.from({ length: n + 1 }, (_, j) => j), curr = new ArrayCtor(n + 1);
    for (let i = 1; i <= m; ++i) {
      curr[0] = i;
      const ca = a.charCodeAt(i - 1);
      for (let j = 1; j <= n; ++j) {
        curr[j] = MathObj.min(prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + (ca === b.charCodeAt(j - 1) ? 0 : 1));
      }
      [prev, curr] = [curr, prev];
    }
    return prev[n];
  }

  function splitTokens(s) {
    const tokens = [];
    let start = -1;
    for (let i = 0; i <= s.length; ++i) {
      const ch = i < s.length ? s.charCodeAt(i) : 0;
      if ((ch >= 97 && ch <= 122) || (ch >= 48 && ch <= 57)) {
        if (start < 0) start = i;
      } else if (start >= 0) {
        tokens.push(s.slice(start, i));
        start = -1;
      }
    }
    return tokens;
  }

  function rankNearMatches(query) {
    const q = StringCtor(query).toLowerCase(), qTokens = splitTokens(q), scored = [];
    for (let i = 0; i < suggestionNames.length; ++i) {
      const name = suggestionNames[i], cand = name.toLowerCase();
      let score = -1;
      if (cand === q) score = 1000;
      else if (cand.startsWith(q) || q.startsWith(cand)) score = 800 - MathObj.abs(cand.length - q.length);
      else if (cand.includes(q) || (q.length >= 3 && q.includes(cand))) score = 650 - MathObj.abs(cand.length - q.length);
      else {
        const cTokens = splitTokens(cand);
        let shared = 0;
        for (const qt of qTokens) if (cTokens.includes(qt)) ++shared;
        const dist = levenshtein(q, cand);
        if (shared > 0 || dist <= MathObj.max(2, MathObj.floor(MathObj.max(q.length, cand.length) * 0.45))) {
          score = shared * 150 + MathObj.max(0, 400 - dist * 60);
        }
      }
      if (score > 0) scored.push({ name, score, idx: i });
    }
    scored.sort((a, b) => (b.score - a.score) || (a.idx - b.idx));
    return scored.slice(0, 5).map((item) => item.name);
  }

  const rejectTrap = () => false;
  const pendingNamespaces = [];
  for (const ns of parseJson(__pendingNamespacesJson || "[]")) {
    if (typeof ns !== "string" || !ns) continue;
    const canonical = ns.startsWith("mcp__") ? ns : ("mcp__" + ns);
    const shortRaw = ns.startsWith("mcp__") ? ns.slice(5) : ns;
    pendingNamespaces.push({
      name: canonical,
      shortName: shortRaw,
      rawSegments: canonical.split("__"),
      shortRawSegments: shortRaw.split("__"),
      segments: segmentsOf(canonical),
      shortSegments: segmentsOf(shortRaw),
    });
  }

  const toolEntries = allToolsList.map((entry) => ({
    entry,
    segments: segmentsOf(entry.js_name),
    rawSegments: entry.js_name.split("__"),
    nsNorm: comparable(entry.namespace),
    shortNsNorm: entry.namespace.startsWith("mcp__")
      ? comparable(entry.namespace.slice(5))
      : comparable(entry.namespace),
  }));

  const namespaceCache = new MapCtor();

  function pendingOf(prefix) {
    const segs = segmentsOf(prefix);
    const rawParts = prefix.split("__");
    let exactNs = null, exactLen = 0, exactTies = null;
    let normNs = null, normLen = 0, normTies = null;
    let isAncestor = false;
    const recordMatch = (pn, len, curNs, curLen, curTies) => {
      if (len > curLen) return [pn, len, null];
      if (len === curLen && curNs && curNs.name !== pn.name) {
        const list = curTies ? curTies : [curNs.name];
        if (!list.includes(pn.name)) list.push(pn.name);
        return [curNs, curLen, list];
      }
      return [curNs, curLen, curTies];
    };
    for (const pn of pendingNamespaces) {
      for (const candRaw of [pn.rawSegments, pn.shortRawSegments]) {
        if (rawParts.length > candRaw.length && startsWithSegs(rawParts, candRaw)) {
          [exactNs, exactLen, exactTies] = recordMatch(pn, candRaw.length, exactNs, exactLen, exactTies);
        }
      }
      for (const candSegs of [pn.segments, pn.shortSegments]) {
        if (segs.length > candSegs.length && startsWithSegs(segs, candSegs)) {
          [normNs, normLen, normTies] = recordMatch(pn, candSegs.length, normNs, normLen, normTies);
        } else if (segs.length <= candSegs.length && startsWithSegs(candSegs, segs)) {
          isAncestor = true;
        }
      }
    }
    let matchedNs = null;
    let matchedLen = 0;
    if (exactTies) {
      throw ambiguousError("tools." + prefix, exactTies, "namespace");
    }
    if (exactNs) {
      matchedNs = exactNs;
      matchedLen = exactLen;
    } else if (normTies) {
      throw ambiguousError("tools." + prefix, normTies, "namespace");
    } else if (normNs) {
      matchedNs = normNs;
      matchedLen = normLen;
    }
    if (!matchedNs && !isAncestor) return undefined;
    const label = "tools." + prefix;
    const callName = matchedNs
      ? [matchedNs.name, ...rawParts.slice(matchedLen)].join("__")
      : "";
    const target = matchedNs ? makeToolFn(callName) : (() => {});
    return new ProxyCtor(target, {
      get(obj, prop, receiver) {
        if (typeof prop !== "string" || prop === "then" || prop === "toJSON") return undefined;
        if (matchedNs && prop in obj) return ReflectObj.get(obj, prop, receiver);
        const child = namespaceOf(prefix + "__" + prop);
        if (child === undefined) {
          throw new TypeErrorCtor("Unknown tool '" + label + "." + prop + "'. await api(\"" + prefix + "\") shows matching APIs.");
        }
        return child;
      },
      apply(obj, self, args) {
        if (matchedNs) return ReflectObj.apply(obj, self, args);
        throw new TypeErrorCtor(label + " is a namespace, not a tool: call one of its tools, " + label + ".<tool>(args). await api(\"" + prefix + "\") shows them.");
      },
      set: rejectTrap, defineProperty: rejectTrap, deleteProperty: rejectTrap, setPrototypeOf: rejectTrap,
    });
  }

  function namespaceOf(prefix) {
    if (namespaceCache.has(prefix)) return namespaceCache.get(prefix);
    const segs = segmentsOf(prefix);
    const members = () => {};
    const keys = [];
    const seenKeys = new SetCtor();
    const memberComparable = new MapCtor();
    const ambiguousMemberNames = new MapCtor();
    const ambiguousMemberKeys = new MapCtor();
    const memberOwners = new MapCtor();
    const addMember = (key, fn, rawName) => {
      if (!key) return;
      if (seenKeys.has(key)) {
        if (hasOwn(members, key) && members[key] === fn) return;
        const owner = memberOwners.get(key);
        addUnique(ambiguousMemberKeys, key, [owner, rawName]);
        const norm = comparable(key);
        if (norm) {
          const prev = memberComparable.get(norm);
          memberComparable.set(norm, null);
          addUnique(ambiguousMemberNames, norm,
            prev !== key ? [prev, owner, rawName] : [owner, rawName]);
        }
        return;
      }
      seenKeys.add(key);
      keys.push(key);
      memberOwners.set(key, rawName);
      defineRO(members, key, fn, true);
      registerComparable(memberComparable, ambiguousMemberNames, key, key);
    };

    for (const item of toolEntries) {
      if (item.segments.length > segs.length && startsWithSegs(item.segments, segs)) {
        const key = item.rawSegments.slice(segs.length).join("__");
        addMember(key, rawToolsTarget[item.entry.name], item.entry.name);
      }
    }
    if (keys.length === 0 && segs.length === 1) {
      const wantedNs = segs[0];
      for (const item of toolEntries) {
        if ((item.nsNorm && item.nsNorm === wantedNs) ||
            (item.shortNsNorm && item.shortNsNorm === wantedNs)) {
          const nsPrefix = item.entry.namespace + "__";
          const prefixMcp = item.entry.namespace.startsWith("mcp__")
            ? nsPrefix
            : ("mcp__" + item.entry.namespace + "__");
          const shortKey = item.entry.js_name.startsWith(prefixMcp)
            ? item.entry.js_name.slice(prefixMcp.length)
            : (item.entry.js_name.startsWith(nsPrefix)
                ? item.entry.js_name.slice(nsPrefix.length)
                : (item.rawSegments.length > 1 ? item.rawSegments.slice(item.rawSegments.length - 1).join("__") : item.entry.js_name));
          addMember(shortKey, rawToolsTarget[item.entry.name], item.entry.name);
        }
      }
    }

    let value;
    if (keys.length === 0) {
      value = pendingOf(prefix);
    } else {
      freeze(members);
      const label = "tools." + prefix;
      value = new ProxyCtor(members, {
        apply() {
          throw new TypeErrorCtor(
            label + " is a namespace, not a tool: call one of its tools, e.g. " +
            label + "." + keys[0] + "(args). await api(\"" + prefix + "\") shows them."
          );
        },
        get(obj, prop, receiver) {
          if (typeof prop === "symbol") return ReflectObj.get(obj, prop, receiver);
          const exactAmbiguous = ambiguousMemberKeys.get(prop);
          if (exactAmbiguous) {
            throw ambiguousError(label + "." + prop, exactAmbiguous, "tool");
          }
          if (hasOwn(obj, prop)) return obj[prop];
          if (prop === "then" || prop === "toJSON") return undefined;
          const norm = comparable(prop);
          const unique = memberComparable.get(norm);
          if (typeof unique === "string" && hasOwn(obj, unique)) return obj[unique];
          const nearAmbiguous = ambiguousMemberNames.get(norm);
          if (nearAmbiguous) {
            throw ambiguousError(label + "." + prop, nearAmbiguous, "tool");
          }
          const child = namespaceOf(prefix + "__" + prop);
          if (child !== undefined) return child;
          const wanted = comparable(prop);
          const close = keys.filter((k) => wanted && (comparable(k).includes(wanted) || wanted.includes(comparable(k))));
          let msg = "Unknown tool '" + label + "." + prop + "'.";
          if (close.length > 0) msg += " Did you mean: " + close.slice(0, 5).map((k) => label + "." + k).join(", ") + "?";
          else if (keys.length <= 20) msg += " Available in " + label + ": " + keys.join(", ") + ".";
          msg += " await api(\"" + prefix + "\") shows its tools.";
          throw new TypeErrorCtor(msg);
        },
        set: rejectTrap, defineProperty: rejectTrap, deleteProperty: rejectTrap, setPrototypeOf: rejectTrap,
      });
    }
    namespaceCache.set(prefix, value);
    return value;
  }

  const toolsProxy = new ProxyCtor(rawToolsTarget, {
    get(target, prop, receiver) {
      if (typeof prop === "symbol") return ReflectObj.get(target, prop, receiver);
      if (hasOwn(target, prop)) return target[prop];
      if (prop === "then" || prop === "toJSON") return undefined;
      const norm = comparable(prop);
      const unique = comparableToolMap.get(norm);
      if (typeof unique === "string" && hasOwn(target, unique)) return target[unique];
      const ambiguous = ambiguousToolNames.get(norm);
      if (ambiguous) {
        throw ambiguousError("Tool name '" + prop + "'", ambiguous, "tool");
      }
      const ns = namespaceOf(prop);
      if (ns !== undefined) return ns;
      const suggestions = rankNearMatches(prop);
      if (suggestions.length > 0) {
        throw new TypeErrorCtor("Unknown tool '" + prop + "'. Did you mean: " + suggestions.join(", ") + "? await api(\"" + prop + "\") shows matching APIs.");
      }
      const preview = availableJsNames.slice(0, 10);
      const suffix = preview.length > 0
        ? " Available tools: " + preview.join(", ") + (availableJsNames.length > 10 ? ", ..." : ".")
        : " No callable tools are available.";
      throw new TypeErrorCtor("Unknown tool '" + prop + "'." + suffix + " await api(\"" + prop + "\") shows matching APIs.");
    },
    set: rejectTrap, defineProperty: rejectTrap, deleteProperty: rejectTrap, setPrototypeOf: rejectTrap,
  });

  const apiFn = freeze(function api() {
    const flat = [];
    const pushFlat = (items) => {
      for (let i = 0; i < items.length; ++i) {
        const item = items[i];
        if (ArrayCtor.isArray(item)) pushFlat(item);
        else flat.push(item);
      }
    };
    pushFlat(arguments);
    let payload;
    try {
      payload = stringify(flat);
    } catch (err) {
      return PromiseCtor.reject(new TypeErrorCtor("api: arguments must be JSON-serializable"));
    }
    return __discover("api", stringify({ args_json: payload }));
  });

  const searchToolsFn = freeze(function searchTools(query, options) {
    if (typeof query !== "string") return PromiseCtor.reject(new TypeErrorCtor("searchTools: query must be a string"));
    const req = { query };
    if (options !== undefined && options !== null) {
      if (typeof options !== "object" || ArrayCtor.isArray(options)) {
        return PromiseCtor.reject(new TypeErrorCtor("searchTools: options must be an object"));
      }
      if (options.limit !== undefined) {
        if (typeof options.limit !== "number" || !NumberCtor.isFinite(options.limit) ||
            options.limit < 0 || MathObj.floor(options.limit) !== options.limit) {
          return PromiseCtor.reject(new TypeErrorCtor("searchTools: options.limit must be a non-negative integer"));
        }
        req.limit = options.limit;
      }
      if (options.namespace !== undefined) {
        if (typeof options.namespace !== "string") {
          return PromiseCtor.reject(new TypeErrorCtor("searchTools: options.namespace must be a string"));
        }
        req.namespace_filter = options.namespace;
      }
    }
    return __discover("search_tools", stringify(req));
  });

  const makeNameDiscover = (fnName, action) => freeze((name) => {
    if (typeof name !== "string" || !name) {
      return PromiseCtor.reject(new TypeErrorCtor(fnName + ": name must be a non-empty string"));
    }
    return __discover(action, stringify({ name }));
  });

  const batchFn = freeze(function batch(items, fn, concurrency) {
    if (!ArrayCtor.isArray(items)) {
      return PromiseCtor.reject(new TypeErrorCtor("batch: items must be an array"));
    }
    if (typeof fn !== "function") {
      return PromiseCtor.reject(new TypeErrorCtor("batch: fn must be a function"));
    }
    let limit = 8;
    if (concurrency !== undefined) {
      if (typeof concurrency !== "number" || !NumberCtor.isFinite(concurrency) ||
          concurrency < 1 || MathObj.floor(concurrency) !== concurrency) {
        return PromiseCtor.reject(new TypeErrorCtor("batch: concurrency must be a positive integer"));
      }
      limit = concurrency;
    }
    if (items.length === 0) return PromiseCtor.resolve([]);
    const results = new ArrayCtor(items.length);
    let nextIndex = 0;
    let settled = false;
    let completed = 0;
    return new PromiseCtor((resolve, reject) => {
      const worker = () => {
        if (settled) return;
        const idx = nextIndex++;
        if (idx >= items.length) return;
        PromiseCtor.resolve().then(() => fn(items[idx], idx)).then(
          (val) => {
            if (settled) return;
            results[idx] = val;
            if (++completed === items.length) {
              settled = true;
              resolve(results);
            } else {
              worker();
            }
          },
          (err) => {
            if (settled) return;
            settled = true;
            reject(err);
          }
        );
      };
      const count = MathObj.min(limit, items.length);
      for (let i = 0; i < count; ++i) worker();
    });
  });

  const parallelFn = freeze(function parallel(tasks, concurrency) {
    if (!ArrayCtor.isArray(tasks)) {
      return PromiseCtor.reject(new TypeErrorCtor("parallel: tasks must be an array"));
    }
    return batchFn(tasks, (task) => (typeof task === "function" ? task() : task), concurrency);
  });

  const storeFn = freeze(function store(key, value) {
    if (typeof key !== "string" || key.length === 0) {
      throw new TypeErrorCtor("store() key must be a non-empty string");
    }
    if (value === undefined) {
      __storeDelete(key);
      return;
    }
    let json;
    try {
      json = stringify(value);
    } catch (err) {
      throw new TypeErrorCtor("store(" + stringify(key) + ") value is not JSON-serializable: " + formatValue(err, false));
    }
    if (typeof json !== "string") {
      throw new TypeErrorCtor("store(" + stringify(key) + ") value is not JSON-serializable");
    }
    __storeSet(key, json);
  });

  const loadFn = freeze(function load(key) {
    if (typeof key !== "string" || key.length === 0) {
      throw new TypeErrorCtor("load() key must be a non-empty string");
    }
    const json = __storeLoad(key);
    return json === undefined ? undefined : parseJson(json);
  });

  const envRaw = parseJson(__workspaceEnvJson || '{"cwd":"","is_git_repo":false,"top_entries":[]}');
  const envObj = freeze({
    cwd: typeof envRaw.cwd === "string" ? envRaw.cwd : "",
    is_git_repo: Boolean(envRaw.is_git_repo),
    top_entries: freeze(ArrayCtor.isArray(envRaw.top_entries) ? envRaw.top_entries.slice() : []),
  });

  const parseDataUrl = (url) => {
    if (typeof url !== "string" || !url.startsWith("data:")) {
      throw new TypeErrorCtor("image(): string input must be a data:<mime>;base64,<data> URL");
    }
    const comma = url.indexOf(",");
    const meta = comma > 5 ? url.slice(5, comma) : "";
    if (!meta.endsWith(";base64")) {
      throw new TypeErrorCtor("image(): data URL must be base64-encoded");
    }
    return [meta.slice(0, meta.length - 7), url.slice(comma + 1)];
  };

  const imageFn = freeze(function image(input) {
    let mime = "";
    let data = "";
    if (typeof input === "string") {
      [mime, data] = parseDataUrl(input);
    } else if (input !== null && typeof input === "object") {
      if (typeof input.image_url === "string") {
        [mime, data] = parseDataUrl(input.image_url);
      } else if (input.image_url && typeof input.image_url === "object" && typeof input.image_url.url === "string") {
        [mime, data] = parseDataUrl(input.image_url.url);
      } else {
        mime = typeof input.mimeType === "string" ? input.mimeType
             : (typeof input.mime_type === "string" ? input.mime_type : "");
        data = typeof input.data === "string" ? input.data : "";
      }
    } else {
      throw new TypeErrorCtor("image(): expected a base64 data URL, { image_url }, or { type: \"image\", data, mimeType }");
    }
    if (!mime || !data) {
      throw new TypeErrorCtor("image(): mimeType and base64 data must be non-empty");
    }
    __emitImage(mime, data);
  });

  delete globalThis.eval;
  defineRO(globalThis, "text", freeze(function text(v) { __emitText(formatValue(v, true)); }), false);
  defineRO(globalThis, "image", imageFn, false);
  defineRO(globalThis, "exit", freeze(function exit() { __triggerExit(); }), false);
  defineRO(globalThis, "console", consoleObj, false);
  defineRO(globalThis, "tools", toolsProxy, true);
  defineRO(globalThis, "ENV", envObj, true);
  defineRO(globalThis, "ALL_TOOLS", freeze(allToolsList), true);
  defineRO(globalThis, "api", apiFn, true);
  defineRO(globalThis, "searchTools", searchToolsFn, true);
  defineRO(globalThis, "describeTool", makeNameDiscover("describeTool", "describe_tool"), true);
  defineRO(globalThis, "describeNamespace", makeNameDiscover("describeNamespace", "describe_namespace"), true);
  defineRO(globalThis, "batch", batchFn, true);
  defineRO(globalThis, "parallel", parallelFn, true);
  defineRO(globalThis, "store", storeFn, true);
  defineRO(globalThis, "load", loadFn, true);

  // Override-mistake-safe prototype hardening & full global lockdown.
  const overrideProps = [
    "constructor", "toString", "valueOf", "toLocaleString", "hasOwnProperty",
    "isPrototypeOf", "propertyIsEnumerable", "name", "message", "stack", "toJSON",
  ];
  const hardened = new SetCtor();
  function hardenChain(p) {
    while (p && (typeof p === "object" || typeof p === "function") && !hardened.has(p)) {
      hardened.add(p);
      for (const key of overrideProps) {
        const desc = getOwnPropertyDescriptor(p, key);
        if (!desc || !desc.configurable || !("value" in desc)) continue;
        const originalValue = desc.value, proto = p;
        defineProperty(proto, key, {
          get() { return originalValue; },
          set(v) {
            if (this === proto) throw new TypeErrorCtor("Cannot assign to read only property '" + key + "'");
            defineProperty(this, key, { value: v, writable: true, enumerable: true, configurable: true });
          },
          enumerable: desc.enumerable,
          configurable: false,
        });
      }
      freeze(p);
      const next = getPrototypeOf(p);
      if (!next || next === p) break;
      p = next;
    }
  }

  for (const fp of [getPrototypeOf(async function() {}), getPrototypeOf(function*() {}), getPrototypeOf(async function*() {})]) {
    hardenChain(fp);
    hardenChain(fp.prototype);
    freeze(fp.constructor);
  }
  for (const it of [[][Symbol.iterator](), ""[Symbol.iterator](), (new Map())[Symbol.iterator](), (new Set())[Symbol.iterator](), "".matchAll(/a/g)]) {
    hardenChain(getPrototypeOf(it));
  }
  for (const name of getOwnPropertyNames(globalThis)) {
    if (name === "globalThis" || name === "tools") continue;
    const desc = getOwnPropertyDescriptor(globalThis, name);
    const val = desc && "value" in desc ? desc.value : null;
    if (val && (typeof val === "object" || typeof val === "function")) {
      const protoDesc = getOwnPropertyDescriptor(val, "prototype");
      if (protoDesc && "value" in protoDesc) hardenChain(protoDesc.value);
      const ctorProto = getPrototypeOf(val);
      if (ctorProto && ctorProto !== Function.prototype && ctorProto !== Object.prototype) freeze(ctorProto);
      freeze(val);
    }
  }
  freeze(globalThis);

  return freeze({
    formatReturn(v) { return v === undefined ? undefined : formatValue(v, true); },
  });
})
)JS";

struct JsRuntimeDeleter {
  void operator()(JSRuntime* rt) const noexcept {
    if (rt != nullptr) {
      JS_FreeRuntime(rt);
    }
  }
};
struct JsContextDeleter {
  void operator()(JSContext* ctx) const noexcept {
    if (ctx != nullptr) {
      JS_FreeContext(ctx);
    }
  }
};
using UniqueJsRuntime = std::unique_ptr<JSRuntime, JsRuntimeDeleter>;
using UniqueJsContext = std::unique_ptr<JSContext, JsContextDeleter>;

class JsVal {
 public:
  JsVal() noexcept = default;
  JsVal(JSContext* ctx, JSValue val) noexcept : ctx_(ctx), val_(val) {}
  ~JsVal() noexcept { Reset(); }
  JsVal(const JsVal&) = delete;
  JsVal& operator=(const JsVal&) = delete;
  JsVal(JsVal&& o) noexcept
      : ctx_(std::exchange(o.ctx_, nullptr)),
        val_(std::exchange(o.val_, JS_UNDEFINED)) {}
  JsVal& operator=(JsVal&& o) noexcept {
    if (this != &o) {
      Reset();
      ctx_ = std::exchange(o.ctx_, nullptr);
      val_ = std::exchange(o.val_, JS_UNDEFINED);
    }
    return *this;
  }
  void Reset() noexcept {
    if (ctx_ != nullptr) {
      JS_FreeValue(ctx_, val_);
      ctx_ = nullptr;
      val_ = JS_UNDEFINED;
    }
  }
  [[nodiscard]] JSValueConst Get() const noexcept { return val_; }
  [[nodiscard]] JSValue Release() noexcept {
    ctx_ = nullptr;
    return std::exchange(val_, JS_UNDEFINED);
  }

 private:
  JSContext* ctx_{nullptr};
  JSValue val_{JS_UNDEFINED};
};

class JsCString {
 public:
  JsCString(JSContext* ctx, JSValueConst val) noexcept : ctx_(ctx) {
    if (ctx_ != nullptr) {
      ptr_ = JS_ToCStringLen(ctx_, &len_, val);
    }
  }
  ~JsCString() noexcept {
    if (ctx_ != nullptr && ptr_ != nullptr) {
      JS_FreeCString(ctx_, ptr_);
    }
  }
  JsCString(const JsCString&) = delete;
  JsCString& operator=(const JsCString&) = delete;
  JsCString(JsCString&&) = delete;
  JsCString& operator=(JsCString&&) = delete;
  [[nodiscard]] bool Valid() const noexcept { return ptr_ != nullptr; }
  [[nodiscard]] std::string_view View() const noexcept {
    return ptr_ != nullptr ? std::string_view{ptr_, len_} : std::string_view{};
  }
  [[nodiscard]] std::string Copy() const { return std::string{View()}; }

 private:
  JSContext* ctx_{nullptr};
  const char* ptr_{nullptr};
  std::size_t len_{0};
};

struct PendingCallPromise {
  JsVal resolve{};
  JsVal reject{};
};

struct WorkerAllocState {
  static constexpr std::size_t kOomErrorReserveBytes = std::size_t{64} * 1024U;
  std::size_t limit_bytes{0};
  std::size_t used_bytes{0};
  std::size_t reserve_used{0};
  bool oom_triggered{false};
  std::unordered_map<void*, std::vector<std::byte>> blocks{};
};

bool WorkerAllocReserve(WorkerAllocState* st, std::size_t add) noexcept {
  if (st == nullptr || st->limit_bytes == 0U || add == 0U) {
    return true;
  }
  if (!st->oom_triggered) {
    if (add > st->limit_bytes || st->used_bytes > st->limit_bytes - add) {
      st->oom_triggered = true;
      return false;
    }
    return true;
  }
  // Reserve a small headroom after OOM triggers so QuickJS can allocate its
  // uncatchable InternalError object instead of throwing catchable JS_NULL.
  if (add <= WorkerAllocState::kOomErrorReserveBytes &&
      st->reserve_used <= WorkerAllocState::kOomErrorReserveBytes - add) {
    st->reserve_used += add;
    return true;
  }
  return false;
}

void* WorkerJsMalloc(void* opaque, std::size_t size) noexcept {
  auto* st = static_cast<WorkerAllocState*>(opaque);
  if (st == nullptr || size == 0U || !WorkerAllocReserve(st, size)) {
    return nullptr;
  }
  std::vector<std::byte> buf(size);
  void* ptr = buf.data();
  st->used_bytes += size;
  st->blocks.emplace(ptr, std::move(buf));
  return ptr;
}

void* WorkerJsCalloc(void* opaque, std::size_t count,
                     std::size_t size) noexcept {
  if (count == 0U || size == 0U ||
      size > std::numeric_limits<std::size_t>::max() / count) {
    return nullptr;
  }
  return WorkerJsMalloc(opaque, count * size);
}

void WorkerJsFree(void* opaque, void* ptr) noexcept {
  auto* st = static_cast<WorkerAllocState*>(opaque);
  if (st == nullptr || ptr == nullptr) {
    return;
  }
  const auto it = st->blocks.find(ptr);
  if (it == st->blocks.end()) {
    return;
  }
  const std::size_t freed = it->second.size();
  st->used_bytes = freed <= st->used_bytes ? (st->used_bytes - freed) : 0U;
  st->blocks.erase(it);
}

void* WorkerJsRealloc(void* opaque, void* ptr, std::size_t size) noexcept {
  if (ptr == nullptr) {
    return WorkerJsMalloc(opaque, size);
  }
  if (size == 0U) {
    WorkerJsFree(opaque, ptr);
    return nullptr;
  }
  auto* st = static_cast<WorkerAllocState*>(opaque);
  if (st == nullptr) {
    return nullptr;
  }
  const auto it = st->blocks.find(ptr);
  if (it == st->blocks.end()) {
    return nullptr;
  }
  const std::size_t old_size = it->second.size();
  if (size <= old_size && size >= old_size / 2U) {
    return ptr;
  }
  if (size > old_size && !WorkerAllocReserve(st, size - old_size)) {
    return nullptr;
  }
  std::vector<std::byte> next(size);
  std::memcpy(next.data(), ptr, std::min(old_size, size));
  void* next_ptr = next.data();
  st->used_bytes =
      old_size <= st->used_bytes ? (st->used_bytes - old_size + size) : size;
  st->blocks.erase(it);
  st->blocks.emplace(next_ptr, std::move(next));
  return next_ptr;
}

constexpr JSMallocFunctions kWorkerMallocFuncs{
    .js_calloc = WorkerJsCalloc,
    .js_malloc = WorkerJsMalloc,
    .js_free = WorkerJsFree,
    .js_realloc = WorkerJsRealloc,
    .js_malloc_usable_size = nullptr,
};

struct WorkerState {
  pike::PipeFramer* ipc_framer{nullptr};
  WorkerAllocState alloc_state{};
  std::optional<std::chrono::steady_clock::time_point> deadline{};
  std::optional<std::chrono::steady_clock::time_point> timer_paused_at{};
  std::uint64_t memory_limit_bytes{kDefaultMemoryLimitBytes};
  std::uint64_t max_output_chars{kDefaultWorkerMaxOutputChars};
  std::uint64_t max_output_items{kDefaultWorkerMaxOutputItems};
  std::uint64_t max_tool_calls{kDefaultMaxToolCalls};
  std::uint64_t total_output_chars{0};
  std::uint64_t total_output_items{0};
  std::size_t emitted_image_count{0};
  std::size_t emitted_image_bytes{0};
  std::uint64_t tool_calls_started{0};
  std::uint64_t next_call_id{1};
  std::uint64_t next_discover_id{1};
  std::unordered_map<std::uint64_t, PendingCallPromise> pending_calls{};
  std::unordered_map<std::uint64_t, PendingCallPromise> pending_discovers{};
  std::deque<std::string> pending_host_frames{};
  std::map<std::string, std::string> initial_store{};
  std::map<std::string, std::string> current_store{};
  std::size_t current_store_bytes{0};
  std::set<std::string> touched_store_keys{};
  bool stdin_nonblocking{false};
  bool output_truncated{false};
  bool output_truncated_notified{false};
  bool exited_early{false};
  bool call_limit_exceeded{false};
  bool timed_out{false};
  bool cancelled{false};
};

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
// Diagnostic escape hatch used by `scripts/audit_worker_syscalls.py` to trace
// the syscall surface the filter must cover. It only reads the parent-supplied
// environment, so it grants nothing an operator could not already do.
bool SeccompDisabledByEnv() noexcept {
  const char* value = std::getenv("PIKE_CODEMODE_SECCOMP");
  return value != nullptr && std::string_view{value} == "off";
}

void InstallWorkerSeccompFilter() noexcept {
  if constexpr (kAddressSanitizerActive) {
    return;
  }
#if defined(__x86_64__)
  constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
  constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_AARCH64;
#endif
  constexpr auto kAllowSyscalls = std::to_array<std::uint32_t>({
      __NR_read,         __NR_write,          __NR_fcntl,
      __NR_brk,          __NR_mmap,           __NR_munmap,
      __NR_mprotect,     __NR_mremap,         __NR_madvise,
      __NR_futex,        __NR_clock_gettime,  __NR_rt_sigreturn,
      __NR_rt_sigaction, __NR_rt_sigprocmask, __NR_sigaltstack,
      __NR_exit,         __NR_exit_group,     __NR_restart_syscall,
      __NR_sched_yield,  __NR_getpid,         __NR_gettid,
      __NR_tgkill,
#ifdef __NR_gettimeofday
      __NR_gettimeofday,
#endif
#ifdef __NR_getrandom
      __NR_getrandom,
#endif
#ifdef __NR_rseq
      __NR_rseq,
#endif
#ifdef __NR_poll
      __NR_poll,
#endif
#ifdef __NR_ppoll
      __NR_ppoll,
#endif
  });

  constexpr std::size_t kAllowCount = kAllowSyscalls.size();
  static_assert(kAllowCount < 200U, "BPF jump offset fits in uint8_t");
  std::array<struct sock_filter, kAllowCount + 6U> prog{};
  std::size_t idx = 0U;
  // Verify syscall architecture matches host native ABI.
  prog[idx++] =
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch)));
  prog[idx++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0);
  prog[idx++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
  // Load syscall number.
  prog[idx++] =
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr)));
  for (std::size_t i = 0U; i < kAllowCount; ++i) {
    const auto jump_to_allow = static_cast<std::uint8_t>(kAllowCount - i);
    prog[idx++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kAllowSyscalls[i],
                           jump_to_allow, 0);
  }
  // Default deny: return EPERM (blocks
  // open/openat/socket/connect/execve/clone/etc.).
  prog[idx++] = BPF_STMT(
      BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(EPERM) &
                                            SECCOMP_RET_DATA));
  prog[idx++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

  struct sock_fprog fprog{
      .len = static_cast<unsigned short>(idx),
      .filter = prog.data(),
  };
  (void)::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &fprog);
}
#endif

// Returns the pre-filter RLIMIT_STACK soft limit so ExecuteScript() never
// needs prlimit64 after seccomp is installed (allowing prlimit64 without
// argument filtering would let a compromised worker alter other same-UID
// processes' rlimits).
rlim_t ApplyWorkerHardening() noexcept {
  (void)std::signal(SIGPIPE, SIG_IGN);
  (void)::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  rlim_t stack_limit_bytes = RLIM_INFINITY;
  struct rlimit stack_lim{};
  if (::getrlimit(RLIMIT_STACK, &stack_lim) == 0) {
    stack_limit_bytes = stack_lim.rlim_cur;
  }
  const struct rlimit zero{.rlim_cur = 0, .rlim_max = 0};
  (void)::setrlimit(RLIMIT_CORE, &zero);
  struct rlimit nofile{};
  if (::getrlimit(RLIMIT_NOFILE, &nofile) == 0) {
    constexpr rlim_t kMaxWorkerFds = 64;
    nofile.rlim_cur = std::min(nofile.rlim_cur, kMaxWorkerFds);
    nofile.rlim_max = std::min(nofile.rlim_max, kMaxWorkerFds);
    (void)::setrlimit(RLIMIT_NOFILE, &nofile);
  }
  if constexpr (!kAddressSanitizerActive) {
    (void)::setrlimit(RLIMIT_NPROC, &zero);
  }
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
  if (!SeccompDisabledByEnv()) {
    InstallWorkerSeccompFilter();
  }
#endif
  return stack_limit_bytes;
}

bool SetStdinNonBlocking(bool enable) noexcept {
  const int flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  const int next = enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
  return ::fcntl(STDIN_FILENO, F_SETFL, next) == 0;
}

bool ReadStdinFrames(pike::PipeFramer& framer,
                     std::deque<std::string>& out_frames, bool& out_cancelled,
                     bool blocking, bool check_cancel) {
  std::array<char, kReadChunkBytes> chunk{};
  while (!out_cancelled && (!blocking || out_frames.empty())) {
    const ssize_t n = ::read(STDIN_FILENO, chunk.data(), chunk.size());
    if (n > 0) {
      const pike::Status st = framer.Feed(
          std::string_view{chunk.data(), static_cast<std::size_t>(n)},
          [&](std::string_view line) -> pike::Status {
            if (check_cancel) {
              const auto doc = pike::json::ParseDoc(line);
              if (doc.has_value() && doc->Root().IsObject() &&
                  doc->Root().GetString("type") ==
                      std::optional<std::string_view>{"cancel"}) {
                out_cancelled = true;
                return pike::Fail(pike::ErrorCode::kCancelled, "cancelled");
              }
            }
            out_frames.emplace_back(line);
            return pike::Ok();
          });
      if (out_cancelled) {
        return true;
      }
      if (!st.has_value() && blocking) {
        return false;
      }
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (!blocking && n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return true;
    }
    if (!blocking) {
      out_cancelled = true;
    }
    return false;
  }
  return true;
}

template <typename WireT>
bool EmitWireFrame(pike::PipeFramer& framer, const WireT& msg) {
  const std::string payload = pike::json::ToJsonString(msg);
  if (payload.empty() || !framer.EnqueueLine(payload).has_value()) {
    framer.ClearOutbound();
    return false;
  }
  const auto flushed = framer.FlushToFd(STDOUT_FILENO);
  if (!flushed.has_value() || !*flushed) {
    framer.ClearOutbound();
    return false;
  }
  return true;
}

void PollStdinNonBlocking(WorkerState& state) {
  if (state.stdin_nonblocking && !state.cancelled &&
      state.ipc_framer != nullptr) {
    (void)ReadStdinFrames(*state.ipc_framer, state.pending_host_frames,
                          state.cancelled, /*blocking=*/false,
                          /*check_cancel=*/true);
  }
}

bool ShouldInterrupt(WorkerState& state) {
  if (state.exited_early || state.call_limit_exceeded || state.cancelled ||
      state.timed_out) {
    return true;
  }
  if (!state.timer_paused_at.has_value() && state.deadline.has_value() &&
      std::chrono::steady_clock::now() >= *state.deadline) {
    state.timed_out = true;
    return true;
  }
  PollStdinNonBlocking(state);
  return state.cancelled;
}

int JsInterruptHandler(JSContext* /*ctx*/, void* opaque) {
  auto* state = static_cast<WorkerState*>(opaque);
  return (state != nullptr && ShouldInterrupt(*state)) ? 1 : 0;
}

bool TryRecordOutput(WorkerState& state, std::string_view text) {
  if (state.total_output_items >= state.max_output_items ||
      state.total_output_chars >= state.max_output_chars) {
    state.output_truncated = true;
    return false;
  }
  ++state.total_output_items;
  state.total_output_chars += text.size();
  return true;
}

std::string ClampOutputChunk(WorkerState& state, std::string_view raw) {
  const std::uint64_t remaining =
      state.max_output_chars > state.total_output_chars
          ? (state.max_output_chars - state.total_output_chars)
          : 0U;
  if (raw.size() <= remaining) {
    return std::string{raw};
  }
  state.output_truncated = true;
  return std::string{raw.substr(0, static_cast<std::size_t>(remaining))};
}

JSValue ThrowUncatchableError(JSContext* ctx) {
  JSValue err = JS_NewError(ctx);
  if (!JS_IsException(err)) {
    JS_SetUncatchableError(ctx, err);
    return JS_Throw(ctx, err);
  }
  return JS_EXCEPTION;
}

JSValue EmitOutputChunk(JSContext* ctx, WorkerState& state,
                        std::string_view channel, std::string level,
                        std::string_view raw) {
  std::string piece = ClampOutputChunk(state, raw);
  if (TryRecordOutput(state, piece)) {
    const bool truncated_here = state.output_truncated;
    if (truncated_here) {
      state.output_truncated_notified = true;
    }
    if (state.ipc_framer == nullptr ||
        !EmitWireFrame(*state.ipc_framer,
                       WorkerOutputWire{.type = "output",
                                        .channel = std::string{channel},
                                        .level = std::move(level),
                                        .text = std::move(piece),
                                        .truncated = truncated_here})) {
      state.cancelled = true;
      return ThrowUncatchableError(ctx);
    }
  } else if (state.output_truncated && !state.output_truncated_notified &&
             state.ipc_framer != nullptr) {
    state.output_truncated_notified = true;
    (void)EmitWireFrame(
        *state.ipc_framer,
        WorkerOutputWire{
            .type = "output", .channel = "truncated", .truncated = true});
  }
  return JS_UNDEFINED;
}

JSValue NativeEmitText(JSContext* ctx, JSValueConst, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 1) {
    return JS_UNDEFINED;
  }
  const JsCString str{ctx, argv[0]};
  return str.Valid() ? EmitOutputChunk(ctx, *state, "text", {}, str.View())
                     : JS_EXCEPTION;
}

JSValue NativeEmitConsole(JSContext* ctx, JSValueConst, int argc,
                          JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_UNDEFINED;
  }
  const JsCString level{ctx, argv[0]};
  const JsCString body{ctx, argv[1]};
  return (level.Valid() && body.Valid())
             ? EmitOutputChunk(ctx, *state, "console", level.Copy(),
                               body.View())
             : JS_EXCEPTION;
}

JSValue NativeEmitImage(JSContext* ctx, JSValueConst, int argc,
                        JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "image: expected mimeType and base64 data");
  }
  const JsCString mime{ctx, argv[0]};
  const JsCString data{ctx, argv[1]};
  if (!mime.Valid() || !data.Valid()) {
    return JS_EXCEPTION;
  }
  const std::string_view mv = mime.View();
  const std::string_view dv = data.View();
  if (mv != "image/png" && mv != "image/jpeg" && mv != "image/gif" &&
      mv != "image/webp") {
    return JS_ThrowTypeError(
        ctx,
        "image: unsupported mimeType (expected image/png, image/jpeg, "
        "image/gif, or image/webp)");
  }
  if (dv.empty()) {
    return JS_ThrowTypeError(ctx, "image: data must not be empty");
  }
  constexpr std::size_t kMaxImagesPerScript = 20U;
  constexpr std::size_t kMaxImageBase64TotalBytes =
      std::size_t{24} * 1024U * 1024U;
  if (state->emitted_image_count >= kMaxImagesPerScript ||
      dv.size() > kMaxImageBase64TotalBytes ||
      state->emitted_image_bytes > kMaxImageBase64TotalBytes - dv.size()) {
    return JS_ThrowRangeError(
        ctx, "image: exceeded per-script image count/size budget");
  }
  if (state->ipc_framer == nullptr ||
      !EmitWireFrame(*state->ipc_framer,
                     WorkerOutputWire{.type = "output",
                                      .channel = "image",
                                      .text = std::string{dv},
                                      .mime_type = std::string{mv}})) {
    state->cancelled = true;
    return ThrowUncatchableError(ctx);
  }
  ++state->emitted_image_count;
  state->emitted_image_bytes += dv.size();
  return JS_UNDEFINED;
}

JSValue NativeTriggerExit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
  if (auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx))) {
    state->exited_early = true;
  }
  return ThrowUncatchableError(ctx);
}

JSValue NativeStoreSet(JSContext* ctx, JSValueConst, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "store: invalid arguments");
  }
  const JsCString key{ctx, argv[0]};
  const JsCString json{ctx, argv[1]};
  if (!key.Valid() || !json.Valid()) {
    return JS_EXCEPTION;
  }
  const std::string_view key_sv = key.View();
  const std::string_view json_sv = json.View();
  if (json_sv.size() > kMaxStoreValueBytes) {
    const std::string key_preview{
        key_sv.substr(0, std::min<std::size_t>(key_sv.size(), 64U))};
    return JS_ThrowRangeError(
        ctx,
        "store(\"%s\") value is %zu bytes of serialized JSON, exceeding "
        "the %zu byte (256 KiB) per-value limit",
        key_preview.c_str(), json_sv.size(), kMaxStoreValueBytes);
  }
  std::string key_str{key_sv};
  std::size_t prev_bytes = 0U;
  if (const auto it = state->current_store.find(key_str);
      it != state->current_store.end()) {
    prev_bytes = it->first.size() + it->second.size();
  }
  const std::size_t base_bytes = state->current_store_bytes >= prev_bytes
                                     ? (state->current_store_bytes - prev_bytes)
                                     : 0U;
  if (key_sv.size() > kMaxStoreTotalBytes ||
      json_sv.size() > kMaxStoreTotalBytes - key_sv.size() ||
      (key_sv.size() + json_sv.size()) > kMaxStoreTotalBytes - base_bytes) {
    const std::string key_preview{
        key_sv.substr(0, std::min<std::size_t>(key_sv.size(), 64U))};
    return JS_ThrowRangeError(
        ctx,
        "store is full: storing \"%s\" (%zu bytes) would exceed the %zu "
        "byte (1 MiB) total store limit. Delete unused keys with "
        "store(key, undefined).",
        key_preview.c_str(), key_sv.size() + json_sv.size(),
        kMaxStoreTotalBytes);
  }
  state->current_store_bytes = base_bytes + key_sv.size() + json_sv.size();
  state->current_store.insert_or_assign(key_str, std::string{json_sv});
  state->touched_store_keys.insert(std::move(key_str));
  return JS_UNDEFINED;
}

JSValue NativeStoreDelete(JSContext* ctx, JSValueConst, int argc,
                          JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 1) {
    return JS_ThrowTypeError(ctx, "store: invalid key");
  }
  const JsCString key{ctx, argv[0]};
  if (!key.Valid()) {
    return JS_EXCEPTION;
  }
  std::string key_str{key.View()};
  if (const auto it = state->current_store.find(key_str);
      it != state->current_store.end()) {
    const std::size_t entry_bytes = it->first.size() + it->second.size();
    state->current_store_bytes =
        state->current_store_bytes >= entry_bytes
            ? (state->current_store_bytes - entry_bytes)
            : 0U;
    state->current_store.erase(it);
  }
  state->touched_store_keys.insert(std::move(key_str));
  return JS_UNDEFINED;
}

JSValue NativeStoreLoad(JSContext* ctx, JSValueConst, int argc,
                        JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 1) {
    return JS_ThrowTypeError(ctx, "load: invalid key");
  }
  const JsCString key{ctx, argv[0]};
  if (!key.Valid()) {
    return JS_EXCEPTION;
  }
  const auto it = state->current_store.find(std::string{key.View()});
  if (it == state->current_store.end()) {
    return JS_UNDEFINED;
  }
  return JS_NewStringLen(ctx, it->second.data(), it->second.size());
}

void PopulateStoreWritesOnCompleted(const WorkerState& state,
                                    WorkerCompleteWire& reply) {
  reply.store_writes.clear();
  if (ParseScriptStopName(reply.script_stop) != ScriptStop::kCompleted) {
    return;
  }
  for (const std::string& key : state.touched_store_keys) {
    const auto cur_it = state.current_store.find(key);
    const auto init_it = state.initial_store.find(key);
    if (cur_it != state.current_store.end()) {
      if (init_it == state.initial_store.end() ||
          cur_it->second != init_it->second) {
        reply.store_writes.emplace(key, cur_it->second);
      }
    } else if (init_it != state.initial_store.end()) {
      reply.store_writes.emplace(key, std::nullopt);
    }
  }
}

template <typename WireT>
JSValue DispatchHostRequest(
    JSContext* ctx, WorkerState& state, std::uint64_t id, const WireT& wire,
    std::unordered_map<std::uint64_t, PendingCallPromise>& pending_map) {
  std::array<JSValue, 2> resolving_funcs{JS_UNDEFINED, JS_UNDEFINED};
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs.data());
  if (JS_IsException(promise)) {
    return JS_EXCEPTION;
  }
  JsVal resolve_fn{ctx, resolving_funcs[0]};
  JsVal reject_fn{ctx, resolving_funcs[1]};
  if (state.ipc_framer == nullptr || !EmitWireFrame(*state.ipc_framer, wire)) {
    JS_FreeValue(ctx, promise);
    state.cancelled = true;
    return ThrowUncatchableError(ctx);
  }
  pending_map.emplace(
      id, PendingCallPromise{std::move(resolve_fn), std::move(reject_fn)});
  return promise;
}

JSValue NativeCallTool(JSContext* ctx, JSValueConst, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "invalid nested tool call invocation");
  }
  if (state->max_tool_calls > 0U &&
      state->tool_calls_started >= state->max_tool_calls) {
    state->call_limit_exceeded = true;
    return ThrowUncatchableError(ctx);
  }
  const JsCString name{ctx, argv[0]};
  const JsCString args_json{ctx, argv[1]};
  if (!name.Valid() || !args_json.Valid()) {
    return JS_EXCEPTION;
  }
  const std::uint64_t call_id = state->next_call_id++;
  ++state->tool_calls_started;
  return DispatchHostRequest(
      ctx, *state, call_id,
      WorkerToolCallWire{.type = "tool_call",
                         .call_id = call_id,
                         .name = name.Copy(),
                         .arguments_json = args_json.Copy()},
      state->pending_calls);
}

JSValue NativeDiscover(JSContext* ctx, JSValueConst, int argc,
                       JSValueConst* argv) {
  auto* state = static_cast<WorkerState*>(JS_GetContextOpaque(ctx));
  if (state == nullptr || argc < 2) {
    return JS_ThrowTypeError(ctx, "invalid discovery invocation");
  }
  const JsCString action{ctx, argv[0]};
  const JsCString payload_json{ctx, argv[1]};
  if (!action.Valid() || !payload_json.Valid()) {
    return JS_EXCEPTION;
  }
  auto parsed = pike::json::FromJsonString<WorkerDiscoverWire>(
      payload_json.View(),
      {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
  if (!parsed.has_value()) {
    return JS_ThrowTypeError(ctx, "invalid discovery arguments");
  }
  const std::uint64_t request_id = state->next_discover_id++;
  parsed->type = "discover";
  parsed->request_id = request_id;
  parsed->action = action.Copy();
  return DispatchHostRequest(ctx, *state, request_id, *parsed,
                             state->pending_discovers);
}

void SettlePendingPromise(JSContext* ctx, PendingCallPromise pending,
                          const HostResultWire& msg,
                          const char* parse_filename) {
  auto call_one = [&](JSValueConst fn, JSValueConst arg) {
    const JsVal ret{ctx, JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg)};
    (void)ret;
  };
  auto reject_with_msg = [&](std::string_view text) {
    const JsVal err_obj{ctx, JS_NewError(ctx)};
    if (!JS_IsException(err_obj.Get())) {
      (void)JS_SetPropertyStr(ctx, err_obj.Get(), "message",
                              JS_NewStringLen(ctx, text.data(), text.size()));
    }
    call_one(pending.reject.Get(), err_obj.Get());
  };

  if (!msg.ok) {
    reject_with_msg(msg.value);
    return;
  }
  if (msg.is_json) {
    const JsVal parsed{ctx, JS_ParseJSON(ctx, msg.value.c_str(),
                                         msg.value.size(), parse_filename)};
    if (JS_IsException(parsed.Get())) {
      const JsVal exc{ctx, JS_GetException(ctx)};
      (void)exc;
      reject_with_msg("Failed to parse structured JSON host response");
      return;
    }
    call_one(pending.resolve.Get(), parsed.Get());
    return;
  }
  const JsVal str_val{ctx,
                      JS_NewStringLen(ctx, msg.value.data(), msg.value.size())};
  call_one(pending.resolve.Get(), str_val.Get());
}

void ProcessHostFrame(JSContext* ctx, WorkerState& state,
                      std::string_view line) {
  const auto doc = pike::json::ParseDoc(line);
  const std::optional<std::string_view> frame_type =
      (doc.has_value() && doc->Root().IsObject())
          ? doc->Root().GetString("type")
          : std::nullopt;
  if (!frame_type.has_value()) {
    return;
  }
  if (*frame_type == "cancel") {
    state.cancelled = true;
    return;
  }
  if (*frame_type == "pause_timer") {
    if (state.deadline.has_value() && !state.timer_paused_at.has_value()) {
      state.timer_paused_at = std::chrono::steady_clock::now();
    }
    return;
  }
  if (*frame_type == "resume_timer") {
    if (state.deadline.has_value() && state.timer_paused_at.has_value()) {
      const auto now = std::chrono::steady_clock::now();
      if (now > *state.timer_paused_at) {
        *state.deadline += (now - *state.timer_paused_at);
      }
      state.timer_paused_at.reset();
    }
    return;
  }
  const bool is_discover = *frame_type == "discover_result";
  if (!is_discover && *frame_type != "tool_result") {
    return;
  }
  const auto msg = pike::json::FromJson<HostResultWire>(doc->Root());
  if (!msg.has_value()) {
    return;
  }
  auto& pending_map =
      is_discover ? state.pending_discovers : state.pending_calls;
  const auto it = pending_map.find(msg->id);
  if (it == pending_map.end()) {
    return;
  }
  PendingCallPromise pending = std::move(it->second);
  pending_map.erase(it);
  SettlePendingPromise(ctx, std::move(pending), *msg,
                       is_discover ? "<discover-result>" : "<tool-result>");
}

struct ExtractedException {
  std::string message{};
  std::string stack{};
  bool is_oom{false};
};

bool LooksLikeOom(std::string_view msg) noexcept {
  return msg.find("out of memory") != std::string_view::npos ||
         msg.find("Out of memory") != std::string_view::npos;
}

std::string FilterStackTrace(std::string_view raw) {
  std::string out;
  for (std::size_t pos = 0U; pos < raw.size();) {
    const std::size_t nl = raw.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? raw.substr(pos)
                                : raw.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? raw.size() : nl + 1U;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1U);
    }
    if (line.empty() || line.find(kPreludeFilename) != std::string_view::npos) {
      continue;
    }
    if (!out.empty()) {
      out.push_back('\n');
    }
    out.append(line);
  }
  return out;
}

ExtractedException ExtractFatalException(JSContext* ctx, JSValueConst exc,
                                         WorkerAllocState& alloc_state) {
  ExtractedException out{};
  const bool is_null_exc = JS_IsNull(exc);
  const bool is_uncatchable = JS_IsUncatchableError(exc);
  const bool oom_triggered = alloc_state.oom_triggered;
  const bool near_memory_limit =
      oom_triggered ||
      (alloc_state.limit_bytes > 0U &&
       alloc_state.used_bytes * 10U >= alloc_state.limit_bytes * 7U);

  struct SuspendLimitGuard {
    WorkerAllocState& st;
    std::size_t saved_limit{0};
    explicit SuspendLimitGuard(WorkerAllocState& s) noexcept
        : st(s), saved_limit(s.limit_bytes) {
      st.limit_bytes = 0U;
    }
    SuspendLimitGuard(const SuspendLimitGuard&) = delete;
    SuspendLimitGuard& operator=(const SuspendLimitGuard&) = delete;
    SuspendLimitGuard(SuspendLimitGuard&&) = delete;
    SuspendLimitGuard& operator=(SuspendLimitGuard&&) = delete;
    ~SuspendLimitGuard() noexcept { st.limit_bytes = saved_limit; }
  } const suspend_limit{alloc_state};

  {
    const JsCString msg{ctx, exc};
    out.message = msg.Valid() ? msg.Copy() : "Uncaught JavaScript exception";
  }
  // Clarify QuickJS TDZ shadowing errors such as `const api = await api(...)`.
  constexpr std::string_view kRefPrefix = "ReferenceError: ";
  constexpr std::string_view kTdzSuffix = " is not initialized";
  if (out.message.starts_with(kRefPrefix) &&
      out.message.ends_with(kTdzSuffix)) {
    std::string_view ident = std::string_view{out.message}.substr(
        kRefPrefix.size(),
        out.message.size() - kRefPrefix.size() - kTdzSuffix.size());
    if (ident.size() >= 2U && ident.front() == '\'' && ident.back() == '\'') {
      ident = ident.substr(1U, ident.size() - 2U);
    }
    if (!ident.empty() && ident.find(' ') == std::string_view::npos) {
      const JsVal global{ctx, JS_GetGlobalObject(ctx)};
      const JSAtom atom = JS_NewAtomLen(ctx, ident.data(), ident.size());
      const int has_global = JS_HasProperty(ctx, global.Get(), atom);
      JS_FreeAtom(ctx, atom);
      if (has_global == 1) {
        const std::string ident_copy{ident};
        out.message += ": the script declares its own ";
        out.message.append(ident_copy);
        out.message += ", which hides the global ";
        out.message.append(ident_copy);
        out.message += "; name the variable differently";
      }
    }
  }
  if (JS_IsObject(exc)) {
    const JsVal stack_val{ctx, JS_GetPropertyStr(ctx, exc, "stack")};
    if (!JS_IsUndefined(stack_val.Get()) && !JS_IsNull(stack_val.Get()) &&
        !JS_IsException(stack_val.Get())) {
      if (const JsCString s{ctx, stack_val.Get()}; s.Valid()) {
        out.stack = FilterStackTrace(s.View());
      }
    }
    if (out.stack.empty()) {
      const JsVal file_val{ctx, JS_GetPropertyStr(ctx, exc, "fileName")};
      const JsVal line_val{ctx, JS_GetPropertyStr(ctx, exc, "lineNumber")};
      std::int32_t line_no = 0;
      if (!JS_IsUndefined(line_val.Get()) &&
          JS_ToInt32(ctx, &line_no, line_val.Get()) == 0 && line_no > 0) {
        std::string fname = kScriptFilename;
        if (JS_IsString(file_val.Get())) {
          if (const JsCString f{ctx, file_val.Get()};
              f.Valid() && !f.View().empty()) {
            fname = f.Copy();
          }
        }
        out.stack = "    at " + fname + ":" + std::to_string(line_no);
      }
    }
  }

  if (oom_triggered || (is_null_exc && near_memory_limit)) {
    out.is_oom = true;
    if (out.message.empty() || out.message == "null" ||
        out.message == "Uncaught JavaScript exception") {
      out.message = "InternalError: out of memory";
    }
  } else if (LooksLikeOom(out.message) &&
             (is_uncatchable ||
              out.message.find("InternalError") != std::string::npos ||
              near_memory_limit)) {
    out.is_oom = true;
  }
  return out;
}

ExtractedException ExtractCurrentException(JSContext* ctx,
                                           WorkerAllocState& alloc_state) {
  const JsVal exc{ctx, JS_GetException(ctx)};
  return ExtractFatalException(ctx, exc.Get(), alloc_state);
}

std::optional<std::vector<std::uint8_t>> CompileToBytecode(
    JSRuntime* rt, std::string_view source, const char* filename,
    WorkerAllocState& alloc_state, ExtractedException& err) {
  UniqueJsContext compile_ctx{JS_NewContextRaw(rt)};
  if (!compile_ctx) {
    err.is_oom = alloc_state.oom_triggered;
    err.message = alloc_state.oom_triggered
                      ? "InternalError: out of memory"
                      : "failed to allocate QuickJS compiler context";
    return std::nullopt;
  }
  if (JS_AddIntrinsicBaseObjects(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicEval(compile_ctx.get()) < 0 ||
      JS_AddIntrinsicBigInt(compile_ctx.get()) < 0) {
    err.is_oom = alloc_state.oom_triggered;
    err.message = alloc_state.oom_triggered
                      ? "InternalError: out of memory"
                      : "failed to initialize QuickJS compiler context";
    return std::nullopt;
  }
  JS_AddIntrinsicRegExpCompiler(compile_ctx.get());

  JsVal compiled{
      compile_ctx.get(),
      JS_Eval(compile_ctx.get(), source.data(), source.size(), filename,
              JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY)};
  if (JS_IsException(compiled.Get())) {
    err = ExtractCurrentException(compile_ctx.get(), alloc_state);
    return std::nullopt;
  }
  std::size_t bc_len = 0U;
  std::uint8_t* raw_bc = JS_WriteObject(compile_ctx.get(), &bc_len,
                                        compiled.Get(), JS_WRITE_OBJ_BYTECODE);
  if (raw_bc == nullptr) {
    err = ExtractCurrentException(compile_ctx.get(), alloc_state);
    return std::nullopt;
  }
  std::vector<std::uint8_t> bytes(raw_bc, raw_bc + bc_len);
  js_free(compile_ctx.get(), raw_bc);
  return bytes;
}

UniqueJsContext CreateLockedExecutionContext(JSRuntime* rt) {
  UniqueJsContext ctx{JS_NewContextRaw(rt)};
  // Explicitly allowlist pure-JS intrinsics only:
  // omit Eval, WeakRef, quickjs-libc, and module loaders.
  if (!ctx || JS_AddIntrinsicBaseObjects(ctx.get()) < 0 ||
      JS_AddIntrinsicDate(ctx.get()) < 0 ||
      JS_AddIntrinsicRegExp(ctx.get()) < 0 ||
      JS_AddIntrinsicJSON(ctx.get()) < 0 ||
      JS_AddIntrinsicProxy(ctx.get()) < 0 ||
      JS_AddIntrinsicMapSet(ctx.get()) < 0 ||
      JS_AddIntrinsicTypedArrays(ctx.get()) < 0 ||
      JS_AddIntrinsicPromise(ctx.get()) < 0 ||
      JS_AddIntrinsicBigInt(ctx.get()) < 0) {
    return {};
  }
  return ctx;
}

void SetReplyError(WorkerCompleteWire& reply, ScriptStop stop,
                   std::string message, std::string stack = {}) {
  reply.script_stop = std::string{ScriptStopName(stop)};
  reply.error_message = std::move(message);
  if (!stack.empty()) {
    reply.error_stack = std::move(stack);
  }
}

void SetScriptError(WorkerCompleteWire& reply, ExtractedException ex) {
  const ScriptStop stop = (ex.is_oom || LooksLikeOom(ex.message))
                              ? ScriptStop::kMemoryLimit
                              : ScriptStop::kScriptError;
  SetReplyError(reply, stop, std::move(ex.message), std::move(ex.stack));
}

void SetWorkerOrOomError(WorkerCompleteWire& reply, std::string_view prefix,
                         ExtractedException ex) {
  if (ex.is_oom) {
    SetScriptError(reply, std::move(ex));
  } else {
    SetReplyError(reply, ScriptStop::kWorkerFailed,
                  std::string{prefix} + ex.message, std::move(ex.stack));
  }
}

bool ApplyInterruptStop(WorkerCompleteWire& reply, const WorkerState& state,
                        std::uint64_t timeout_ms) {
  if (state.exited_early) {
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kCompleted)};
    return true;
  }
  if (state.call_limit_exceeded) {
    SetReplyError(reply, ScriptStop::kCallLimitExceeded,
                  "Script exceeded maximum nested tool call limit (" +
                      std::to_string(state.max_tool_calls) + ")");
    return true;
  }
  if (state.cancelled) {
    SetReplyError(reply, ScriptStop::kAborted,
                  "Script execution was interrupted");
    return true;
  }
  if (state.timed_out) {
    SetReplyError(reply, ScriptStop::kTimedOut,
                  "Script execution timed out after " +
                      std::to_string(timeout_ms) + "ms");
    return true;
  }
  return false;
}

std::optional<JsVal> LoadBytecodeFunction(JSContext* ctx,
                                          const std::vector<std::uint8_t>& bc,
                                          WorkerAllocState& alloc_state,
                                          std::string_view load_prefix,
                                          bool eval_is_script_err,
                                          WorkerCompleteWire& reply) {
  JsVal obj{ctx,
            JS_ReadObject(ctx, bc.data(), bc.size(), JS_READ_OBJ_BYTECODE)};
  if (JS_IsException(obj.Get())) {
    SetWorkerOrOomError(reply, load_prefix,
                        ExtractCurrentException(ctx, alloc_state));
    return std::nullopt;
  }
  JsVal fn{ctx, JS_EvalFunction(ctx, obj.Release())};
  if (JS_IsException(fn.Get())) {
    auto ex = ExtractCurrentException(ctx, alloc_state);
    if (eval_is_script_err) {
      SetScriptError(reply, std::move(ex));
    } else {
      SetWorkerOrOomError(
          reply, "failed to evaluate codemode prelude: ", std::move(ex));
    }
    return std::nullopt;
  }
  return fn;
}

std::optional<JsVal> InstallPrelude(JSContext* ctx,
                                    const std::vector<std::uint8_t>& prelude_bc,
                                    std::string_view callable_tools_json,
                                    std::string_view workspace_env_json,
                                    std::string_view pending_namespaces_json,
                                    WorkerAllocState& alloc_state,
                                    WorkerCompleteWire& err_reply) {
  auto prelude_fn = LoadBytecodeFunction(
      ctx, prelude_bc, alloc_state, "failed to load codemode prelude: ",
      /*eval_is_script_err=*/false, err_reply);
  if (!prelude_fn.has_value()) return std::nullopt;
  const std::array<JsVal, 12> owned_args{
      JsVal{ctx, JS_NewCFunction(ctx, NativeEmitText, "__emitText", 1)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeEmitConsole, "__emitConsole", 2)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeEmitImage, "__emitImage", 2)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeTriggerExit, "__triggerExit", 0)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeCallTool, "__callTool", 2)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeDiscover, "__discover", 2)},
      JsVal{ctx, JS_NewStringLen(ctx, callable_tools_json.data(),
                                 callable_tools_json.size())},
      JsVal{ctx, JS_NewCFunction(ctx, NativeStoreSet, "__storeSet", 2)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeStoreDelete, "__storeDelete", 1)},
      JsVal{ctx, JS_NewCFunction(ctx, NativeStoreLoad, "__storeLoad", 1)},
      JsVal{ctx, JS_NewStringLen(ctx, workspace_env_json.data(),
                                 workspace_env_json.size())},
      JsVal{ctx, JS_NewStringLen(ctx, pending_namespaces_json.data(),
                                 pending_namespaces_json.size())},
  };
  std::array<JSValueConst, 12> argv{};
  for (std::size_t i = 0U; i < owned_args.size(); ++i) {
    argv[i] = owned_args[i].Get();
  }
  JsVal prelude_api{ctx, JS_Call(ctx, prelude_fn->Get(), JS_UNDEFINED,
                                 static_cast<int>(argv.size()), argv.data())};
  if (JS_IsException(prelude_api.Get())) {
    SetWorkerOrOomError(err_reply, "failed to initialize codemode prelude: ",
                        ExtractCurrentException(ctx, alloc_state));
    return std::nullopt;
  }
  return prelude_api;
}

std::optional<ExtractedException> DrainMicrotasks(JSRuntime* rt,
                                                  WorkerState& state) {
  std::size_t jobs_since_poll = 0U;
  while (JS_IsJobPending(rt)) {
    if (jobs_since_poll >= kJobsPerPoll) {
      jobs_since_poll = 0U;
      if (ShouldInterrupt(state)) {
        break;
      }
    }
    JSContext* job_ctx = nullptr;
    const int rc = JS_ExecutePendingJob(rt, &job_ctx);
    if (rc < 0) {
      if (job_ctx != nullptr) {
        return ExtractCurrentException(job_ctx, state.alloc_state);
      }
      break;
    }
    if (rc == 0) {
      break;
    }
    ++jobs_since_poll;
  }
  return std::nullopt;
}

void FinalizeRootPromise(JSContext* ctx, JSValueConst root_promise,
                         JSValueConst format_return_fn,
                         std::optional<ExtractedException> job_err,
                         WorkerState& state, std::uint64_t timeout_ms,
                         WorkerCompleteWire& reply) {
  reply.exited_early = state.exited_early;
  reply.output_truncated_in_worker = state.output_truncated;
  if (ApplyInterruptStop(reply, state, timeout_ms)) {
    return;
  }
  const JSPromiseStateEnum pstate = JS_PromiseState(ctx, root_promise);
  if (pstate == JS_PROMISE_FULFILLED) {
    if (state.alloc_state.oom_triggered) {
      SetReplyError(reply, ScriptStop::kMemoryLimit,
                    "InternalError: out of memory");
      return;
    }
    const JsVal result_val{ctx, JS_PromiseResult(ctx, root_promise)};
    if (!JS_IsUndefined(result_val.Get()) &&
        JS_IsFunction(ctx, format_return_fn)) {
      JSValueConst arg = result_val.Get();
      const JsVal formatted{
          ctx, JS_Call(ctx, format_return_fn, JS_UNDEFINED, 1, &arg)};
      if (JS_IsException(formatted.Get())) {
        SetScriptError(reply, ExtractCurrentException(ctx, state.alloc_state));
        return;
      }
      if (state.alloc_state.oom_triggered) {
        SetReplyError(reply, ScriptStop::kMemoryLimit,
                      "InternalError: out of memory");
        return;
      }
      if (JS_IsString(formatted.Get())) {
        if (const JsCString ret_str{ctx, formatted.Get()}; ret_str.Valid()) {
          std::string piece = ClampOutputChunk(state, ret_str.View());
          if (TryRecordOutput(state, piece)) {
            reply.return_value = std::move(piece);
          }
          reply.output_truncated_in_worker =
              reply.output_truncated_in_worker || state.output_truncated;
        }
      }
    }
    reply.script_stop = std::string{ScriptStopName(ScriptStop::kCompleted)};
    return;
  }
  if (pstate == JS_PROMISE_REJECTED) {
    const JsVal reason{ctx, JS_PromiseResult(ctx, root_promise)};
    JS_PromiseMarkAsHandled(ctx, root_promise);
    SetScriptError(reply,
                   ExtractFatalException(ctx, reason.Get(), state.alloc_state));
    return;
  }
  if (state.alloc_state.oom_triggered) {
    SetReplyError(reply, ScriptStop::kMemoryLimit,
                  "InternalError: out of memory");
    return;
  }
  if (job_err.has_value()) {
    SetScriptError(reply, std::move(*job_err));
    return;
  }
  SetReplyError(reply, ScriptStop::kStalled,
                "Script stalled: top-level promise remained unsettled with no "
                "pending tool calls");
}

WorkerCompleteWire ExecuteScript(
    const HostStartScriptWire& start, pike::PipeFramer& ipc_framer,
    std::deque<std::string>& pending_frames,
    std::optional<std::vector<std::uint8_t>>& cached_prelude_bc,
    rlim_t stack_limit_bytes, bool& clean_for_reuse) {
  clean_for_reuse = false;
  WorkerCompleteWire reply{};
  WorkerState state{};
  state.ipc_framer = &ipc_framer;
  if (start.timeout_ms > 0U) {
    state.deadline = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds{start.timeout_ms};
  }
  state.memory_limit_bytes =
      OrDefault(start.memory_limit_bytes, kDefaultMemoryLimitBytes);
  state.max_output_chars =
      OrDefault(start.max_output_chars, kDefaultWorkerMaxOutputChars);
  state.max_output_items =
      OrDefault(start.max_output_items, kDefaultWorkerMaxOutputItems);
  state.max_tool_calls = start.max_tool_calls;
  state.initial_store = start.initial_store;
  state.current_store = start.initial_store;
  for (const auto& [k, v] : state.current_store) {
    state.current_store_bytes += k.size() + v.size();
  }
  state.pending_host_frames = std::move(pending_frames);
  pending_frames.clear();
  state.stdin_nonblocking = SetStdinNonBlocking(true);

  const std::string workspace_env_json =
      start.workspace_env.has_value()
          ? pike::json::ToJsonString(*start.workspace_env)
          : std::string{R"({"cwd":"","is_git_repo":false,"top_entries":[]})"};

  const std::string callable_tools_json =
      pike::json::ToJsonString(start.callable_tools);
  if (callable_tools_json.empty()) {
    SetReplyError(reply, ScriptStop::kWorkerFailed,
                  "failed to serialize callable tools for prelude");
    return reply;
  }
  const std::string pending_namespaces_json =
      start.pending_namespaces.empty()
          ? std::string{"[]"}
          : pike::json::ToJsonString(start.pending_namespaces);

  state.alloc_state.limit_bytes =
      static_cast<std::size_t>(state.memory_limit_bytes);
  UniqueJsRuntime rt{JS_NewRuntime2(&kWorkerMallocFuncs, &state.alloc_state)};
  if (!rt) {
    SetReplyError(reply, ScriptStop::kWorkerFailed,
                  "failed to create QuickJS runtime");
    return reply;
  }
  const std::uint64_t req_stack =
      OrDefault(start.max_stack_bytes, kDefaultMaxStackBytes);
  std::size_t effective_stack =
      kAddressSanitizerActive
          ? std::max<std::size_t>(static_cast<std::size_t>(req_stack),
                                  std::size_t{2} * 1024U * 1024U)
          : static_cast<std::size_t>(req_stack);
  if (stack_limit_bytes != RLIM_INFINITY && stack_limit_bytes > 0U) {
    const auto safe_cap = static_cast<std::size_t>(stack_limit_bytes / 2U);
    if (safe_cap >= std::size_t{64} * 1024U) {
      effective_stack = std::min(effective_stack, safe_cap);
    }
  }
  JS_SetMaxStackSize(rt.get(), effective_stack);
  JS_SetInterruptHandler(rt.get(), JsInterruptHandler, &state);

  ExtractedException compile_err{};
  if (!cached_prelude_bc.has_value()) {
    auto compiled =
        CompileToBytecode(rt.get(), kPreludeSource, kPreludeFilename,
                          state.alloc_state, compile_err);
    if (!compiled.has_value()) {
      SetWorkerOrOomError(reply, "failed to compile codemode prelude: ",
                          std::move(compile_err));
      return reply;
    }
    cached_prelude_bc = std::move(*compiled);
  }
  const auto& prelude_bc = *cached_prelude_bc;

  {
    std::string_view trimmed_code{start.code};
    while (!trimmed_code.empty() &&
           (trimmed_code.front() == ' ' || trimmed_code.front() == '\t' ||
            trimmed_code.front() == '\n' || trimmed_code.front() == '\r')) {
      trimmed_code.remove_prefix(1U);
    }
    if (trimmed_code.starts_with("```")) {
      SetScriptError(
          reply,
          ExtractedException{
              .message =
                  "SyntaxError: markdown code fences (```) are not allowed",
              .stack = "    at " + std::string{kScriptFilename} + ":1",
          });
      clean_for_reuse = state.pending_host_frames.empty() && !state.cancelled &&
                        !state.timed_out && !state.call_limit_exceeded &&
                        !state.alloc_state.oom_triggered;
      pending_frames = std::move(state.pending_host_frames);
      return reply;
    }
  }

  std::string wrapped_code;
  wrapped_code.reserve(start.code.size() + 40U);
  wrapped_code.append("(async () => {\"use strict\";");
  wrapped_code.append(start.code);
  wrapped_code.append("\n})");

  compile_err = {};
  const auto user_bc = CompileToBytecode(
      rt.get(), wrapped_code, kScriptFilename, state.alloc_state, compile_err);
  if (!user_bc.has_value()) {
    SetScriptError(reply, std::move(compile_err));
    clean_for_reuse = state.pending_host_frames.empty() && !state.cancelled &&
                      !state.timed_out && !state.call_limit_exceeded &&
                      !state.alloc_state.oom_triggered;
    pending_frames = std::move(state.pending_host_frames);
    return reply;
  }

  UniqueJsContext exec_ctx = CreateLockedExecutionContext(rt.get());
  if (!exec_ctx) {
    SetReplyError(reply, ScriptStop::kWorkerFailed,
                  "failed to create locked QuickJS context");
    return reply;
  }
  JS_SetContextOpaque(exec_ctx.get(), &state);

  {
    // Clear pending promise handles before exec_ctx is freed.
    struct Guard {
      WorkerState& st;
      bool& reusable;
      Guard(WorkerState& state_ref, bool& clean_ref) noexcept
          : st(state_ref), reusable(clean_ref) {}
      Guard(const Guard&) = delete;
      Guard& operator=(const Guard&) = delete;
      Guard(Guard&&) = delete;
      Guard& operator=(Guard&&) = delete;
      ~Guard() noexcept {
        reusable = st.pending_calls.empty() && st.pending_discovers.empty() &&
                   st.pending_host_frames.empty() && !st.cancelled &&
                   !st.timed_out && !st.call_limit_exceeded &&
                   !st.alloc_state.oom_triggered;
        st.pending_calls.clear();
        st.pending_discovers.clear();
      }
    } const pending_guard{state, clean_for_reuse};

    const auto prelude_api = InstallPrelude(
        exec_ctx.get(), prelude_bc, callable_tools_json, workspace_env_json,
        pending_namespaces_json, state.alloc_state, reply);
    if (!prelude_api.has_value()) {
      return reply;
    }
    const JsVal format_return_fn{
        exec_ctx.get(),
        JS_GetPropertyStr(exec_ctx.get(), prelude_api->Get(), "formatReturn")};

    const auto user_fn = LoadBytecodeFunction(
        exec_ctx.get(), *user_bc, state.alloc_state,
        "failed to load script bytecode: ", /*eval_is_script_err=*/true, reply);
    if (!user_fn.has_value()) {
      reply.exited_early = state.exited_early;
      reply.output_truncated_in_worker = state.output_truncated;
      return reply;
    }
    const JsVal root_promise{
        exec_ctx.get(),
        JS_Call(exec_ctx.get(), user_fn->Get(), JS_UNDEFINED, 0, nullptr)};
    if (JS_IsException(root_promise.Get())) {
      reply.exited_early = state.exited_early;
      reply.output_truncated_in_worker = state.output_truncated;
      if (!ApplyInterruptStop(reply, state, start.timeout_ms)) {
        SetScriptError(
            reply, ExtractCurrentException(exec_ctx.get(), state.alloc_state));
      }
      PopulateStoreWritesOnCompleted(state, reply);
      return reply;
    }
    if (state.alloc_state.oom_triggered) {
      reply.exited_early = state.exited_early;
      reply.output_truncated_in_worker = state.output_truncated;
      SetReplyError(reply, ScriptStop::kMemoryLimit,
                    "InternalError: out of memory");
      return reply;
    }

    std::optional<ExtractedException> job_err;
    for (;;) {
      job_err = DrainMicrotasks(rt.get(), state);
      if (state.exited_early || state.call_limit_exceeded || state.cancelled ||
          state.timed_out || job_err.has_value()) {
        break;
      }
      const JSPromiseStateEnum pstate =
          JS_PromiseState(exec_ctx.get(), root_promise.Get());
      if (pstate == JS_PROMISE_FULFILLED || pstate == JS_PROMISE_REJECTED) {
        break;
      }
      if (!state.pending_host_frames.empty()) {
        while (!state.pending_host_frames.empty() && !state.cancelled) {
          std::string frame = std::move(state.pending_host_frames.front());
          state.pending_host_frames.pop_front();
          ProcessHostFrame(exec_ctx.get(), state, frame);
        }
        continue;
      }
      PollStdinNonBlocking(state);
      if (state.cancelled) {
        break;
      }
      if (!state.pending_host_frames.empty()) {
        continue;
      }
      if (state.pending_calls.empty() && state.pending_discovers.empty()) {
        break;
      }
      if (!state.timer_paused_at.has_value() && state.deadline.has_value() &&
          std::chrono::steady_clock::now() >= *state.deadline) {
        state.timed_out = true;
        break;
      }
      state.stdin_nonblocking = !SetStdinNonBlocking(false);
      const bool got_frame =
          ReadStdinFrames(ipc_framer, state.pending_host_frames,
                          state.cancelled, /*blocking=*/true,
                          /*check_cancel=*/true);
      state.stdin_nonblocking = SetStdinNonBlocking(true);
      if (!got_frame) {
        state.cancelled = true;
        break;
      }
    }

    FinalizeRootPromise(exec_ctx.get(), root_promise.Get(),
                        format_return_fn.Get(), std::move(job_err), state,
                        start.timeout_ms, reply);
    PopulateStoreWritesOnCompleted(state, reply);
  }
  pending_frames = std::move(state.pending_host_frames);
  return reply;
}

}  // namespace

int RunCodemodeWorkerProcess() noexcept {
  const rlim_t stack_limit_bytes = ApplyWorkerHardening();
  pike::PipeFramer ipc_framer{pike::PipeFramerLimits{
      .max_inbound_line_bytes = kMaxIpcFrameBytes,
      .max_outbound_bytes = kMaxIpcFrameBytes,
      .skip_empty_lines = true,
  }};
  std::deque<std::string> pending_frames;
  std::optional<std::vector<std::uint8_t>> cached_prelude_bc;
  bool handled_any = false;
  for (;;) {
    if (pending_frames.empty()) {
      (void)SetStdinNonBlocking(false);
      bool dummy_cancelled = false;
      if (!ReadStdinFrames(ipc_framer, pending_frames, dummy_cancelled,
                           /*blocking=*/true, /*check_cancel=*/false) ||
          pending_frames.empty()) {
        return handled_any ? 0 : 1;
      }
    }
    const std::string first_line = std::move(pending_frames.front());
    pending_frames.pop_front();

    const auto start =
        pike::json::FromJsonString<HostStartScriptWire>(first_line);
    if (!start.has_value() || start->type != "start") {
      WorkerCompleteWire err{};
      SetReplyError(err, ScriptStop::kWorkerFailed,
                    "codemode worker received invalid start frame");
      (void)EmitWireFrame(ipc_framer, err);
      return 2;
    }
    handled_any = true;
    bool clean_for_reuse = false;
    WorkerCompleteWire result =
        ExecuteScript(*start, ipc_framer, pending_frames, cached_prelude_bc,
                      stack_limit_bytes, clean_for_reuse);
    const ScriptStop stop = ParseScriptStopName(result.script_stop);
    const bool keep_alive =
        start->persistent && clean_for_reuse &&
        (stop == ScriptStop::kCompleted || stop == ScriptStop::kScriptError);
    result.keep_alive = keep_alive;
    if (!EmitWireFrame(ipc_framer, result)) {
      return 0;
    }
    if (!keep_alive) {
      return 0;
    }
  }
}

}  // namespace pike::tools
