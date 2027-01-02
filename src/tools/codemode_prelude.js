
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

  // JSON.stringify drops unsupported object fields and substitutes null for
  // invalid array entries. Reject those values before changing the Store.
  function checkStoreValue(value, ancestors, depth) {
    if (value === null || typeof value === "string" || typeof value === "boolean") return;
    if (typeof value === "number" && NumberCtor.isFinite(value) &&
        (!NumberCtor.isInteger(value) || NumberCtor.isSafeInteger(value))) return;
    if (typeof value !== "object" || depth >= 64 || ancestors.has(value)) {
      throw new TypeErrorCtor("invalid Script Store value");
    }
    const array = ArrayCtor.isArray(value);
    const proto = getPrototypeOf(value);
    if (array ? proto !== ArrayCtor.prototype : proto !== Object.prototype && proto !== null) {
      throw new TypeErrorCtor("expected a plain object or array");
    }
    const keys = ReflectObj.ownKeys(value);
    if (array && keys.length !== value.length + 1) {
      throw new TypeErrorCtor("expected a dense array");
    }
    ancestors.add(value);
    for (const key of keys) {
      if (array && key === "length") continue;
      const field = getOwnPropertyDescriptor(value, key);
      if (typeof key !== "string" || !field.enumerable || !hasOwn(field, "value") ||
          (array && (StringCtor(NumberCtor(key)) !== key || !NumberCtor.isInteger(NumberCtor(key)) ||
                     NumberCtor(key) < 0 || NumberCtor(key) >= value.length))) {
        throw new TypeErrorCtor("invalid Script Store property");
      }
      checkStoreValue(field.value, ancestors, depth + 1);
    }
    ancestors.delete(value);
  }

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
      checkStoreValue(value, new SetCtor(), 0);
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
