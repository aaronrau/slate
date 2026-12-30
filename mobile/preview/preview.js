"use strict";
(() => {
  const output = document.getElementById("document");
  const md = window.markdownit({html: false});

  // Single-pass token annotation: emits interactive task checkboxes, heading IDs,
  // and exact [startLine, endLine) source line ranges without extra DOM passes.

  // Allocation-free fast check for "[ ]", "[x]", "[X]" followed by whitespace or end-of-string.
  function matchTaskPrefix(text) {
    const len = text.length;
    if (len < 3 || text.charCodeAt(0) !== 91 || text.charCodeAt(2) !== 93) return 0;
    const mark = text.charCodeAt(1);
    if (mark !== 32 && mark !== 120 && mark !== 88) return 0;
    if (len === 3) return 3;
    const after = text.charCodeAt(3);
    return (after === 32 || after === 9 || after === 10 || after === 13) ? 4 : 0;
  }

  function isTableBoxBefore(c) {
    return c === 32 || c === 9 || c === 124 || c === 42 || c === 95 || c === 126; // space, tab, |, *, _, ~
  }

  function isTableBoxAfter(c) {
    return c === 32 || c === 9 || c === 10 || c === 13 || c === 124 ||
      c === 44 || c === 59 || c === 46 || c === 41 || c === 42 || c === 95 || c === 126;
  }

  function injectTableCheckboxes(state, inline, rowLine, editable, counter) {
    const children = inline.children;
    if (!children || !children.length) return;
    let out = null;
    for (let j = 0; j < children.length; j++) {
      const c = children[j];
      if (c.type !== "text" || !c.content.includes("[")) {
        if (out) out.push(c);
        continue;
      }
      const s = c.content;
      const len = s.length;
      let pos = 0, last = 0, matched = false;
      while (pos + 2 < len) {
        const idx = s.indexOf("[", pos);
        if (idx < 0 || idx + 2 >= len) break;
        const mark = s.charCodeAt(idx + 1);
        const close = s.charCodeAt(idx + 2);
        if (close === 93 && (mark === 32 || mark === 120 || mark === 88) &&
            (idx === 0 || isTableBoxBefore(s.charCodeAt(idx - 1))) &&
            (idx + 3 === len || isTableBoxAfter(s.charCodeAt(idx + 3)))) {
          if (!out) out = children.slice(0, j);
          if (idx > last) {
            const before = new state.Token("text", "", 0);
            before.content = s.slice(last, idx);
            out.push(before);
          }
          const box = new state.Token("task_checkbox", "", 0);
          box.meta = {line: rowLine, occ: counter.occ++, checked: mark !== 32, editable, inTable: true};
          out.push(box);
          last = idx + 3;
          if (last < len && (s.charCodeAt(last) === 32 || s.charCodeAt(last) === 9)) last++;
          pos = last;
          matched = true;
        } else {
          pos = idx + 1;
        }
      }
      if (matched) {
        if (last < len) {
          const tail = new state.Token("text", "", 0);
          tail.content = s.slice(last);
          out.push(tail);
        }
      } else if (out) {
        out.push(c);
      }
    }
    if (out) inline.children = out;
  }

  function inlinePlainText(children) {
    if (!children) return "";
    let out = "";
    for (let i = 0; i < children.length; i++) {
      const c = children[i];
      if (c.type === "text" || c.type === "code_inline") out += c.content;
      else if (c.type === "softbreak") out += " ";
      else if (c.type === "hardbreak") out += "\n";
    }
    return out;
  }

  md.core.ruler.after("inline", "slate_blocks", state => {
    const tokens = state.tokens;
    const baseLine = state.env.lineOffset || 0;
    const editable = !!state.env.editable;
    const anchors = state.env.anchors || (state.env.anchors = new Map());
    let currentRowLine = -1;
    let inTableCell = false;
    const rowCounter = {occ: 0};
    for (let i = 0; i < tokens.length; i++) {
      const tok = tokens[i];
      if (tok.type === "heading_open") {
        if (tok.map) tok.attrSet("data-src", (tok.map[0] + baseLine) + ":" + (tok.map[1] + baseLine));
        const inline = tokens[i + 1];
        if (inline && inline.type === "inline") {
          const slug = inlinePlainText(inline.children).trim().toLowerCase()
            .replace(/[^\p{L}\p{N}\s_-]/gu, "").replace(/\s+/g, "-");
          const count = anchors.get(slug) || 0;
          anchors.set(slug, count + 1);
          tok.attrSet("id", "heading-" + slug + (count ? "-" + count : ""));
        }
      } else if (tok.type === "list_item_open") {
        const next = tokens[i + 1];
        const maybeInline = next && next.type === "paragraph_open" ? tokens[i + 2] : null;
        if (next && next.type === "paragraph_open" && next.hidden && next.map) {
          tok.attrSet("data-src", (next.map[0] + baseLine) + ":" + (next.map[1] + baseLine));
        } else if (tok.map && (!next || next.type !== "paragraph_open")) {
          tok.attrSet("data-src", (tok.map[0] + baseLine) + ":" + (tok.map[1] + baseLine));
        }
        if (maybeInline && maybeInline.type === "inline" && maybeInline.children && maybeInline.children.length) {
          const first = maybeInline.children[0];
          if (first.type === "text" && tok.map) {
            const prefixLen = matchTaskPrefix(first.content);
            if (prefixLen) {
              const checked = first.content.charCodeAt(1) !== 32;
              first.content = first.content.slice(prefixLen);
              const box = new state.Token("task_checkbox", "", 0);
              box.meta = {line: tok.map[0] + baseLine, checked, editable, inTable: false};
              maybeInline.children.unshift(box);
              tok.attrJoin("class", "task-item");
            }
          }
        }
      } else if (tok.type === "paragraph_open") {
        if (!tok.hidden && tok.map) tok.attrSet("data-src", (tok.map[0] + baseLine) + ":" + (tok.map[1] + baseLine));
      } else if (tok.type === "tr_open") {
        if (tok.map) {
          currentRowLine = tok.map[0] + baseLine;
          rowCounter.occ = 0;
          tok.attrSet("data-src", currentRowLine + ":" + (tok.map[1] + baseLine));
        } else {
          currentRowLine = -1;
        }
      } else if (tok.type === "tr_close") {
        currentRowLine = -1;
      } else if (tok.type === "th_open" || tok.type === "td_open") {
        inTableCell = true;
      } else if (tok.type === "th_close" || tok.type === "td_close") {
        inTableCell = false;
      } else if (tok.type === "inline" && inTableCell && currentRowLine >= 0) {
        injectTableCheckboxes(state, tok, currentRowLine, editable, rowCounter);
      } else if (tok.type === "hr") {
        if (tok.map) tok.attrSet("data-src", (tok.map[0] + baseLine) + ":" + (tok.map[1] + baseLine));
      }
    }
  });

  md.renderer.rules.task_checkbox = (tokens, index) => {
    const {line, occ, checked, editable, inTable} = tokens[index].meta;
    return '<input type="checkbox" class="task-box' + (inTable ? ' task-box-table' : '') +
      '" data-task-line="' + line + '"' +
      (occ !== undefined ? ' data-task-occ="' + occ + '"' : '') +
      (checked ? " checked" : "") + (editable ? "" : " disabled") + ">";
  };

  function resolveLocalAsset(src, base) {
    if (!src || !base) return null;
    const trimmed = src.trim();
    if (!trimmed || trimmed.startsWith("#") || trimmed.startsWith("//") || /^[a-z][a-z0-9+.-]*:/i.test(trimmed)) {
      return null;
    }
    try {
      const baseUrl = new URL(base);
      const resolved = new URL(trimmed, baseUrl);
      return resolved.origin === baseUrl.origin ? resolved.href : null;
    } catch {
      return null;
    }
  }

  const normalImage = md.renderer.rules.image;
  md.renderer.rules.image = (tokens, index, options, env, self) => {
    const token = tokens[index];
    const resolved = resolveLocalAsset(token.attrGet("src") || "", env && env.imageBase);
    if (resolved) token.attrSet("src", resolved);
    return normalImage(tokens, index, options, env, self);
  };

  function srcAttr(token, env) {
    if (!token.map) return "";
    const base = env.lineOffset || 0;
    return ' data-src="' + (token.map[0] + base) + ":" + (token.map[1] + base) + '"';
  }

  const normalFence = md.renderer.rules.fence;
  md.renderer.rules.fence = (tokens, index, options, env, self) => {
    const token = tokens[index];
    if (token.info.trim().split(/\s+/)[0].toLowerCase() !== "mermaid") {
      const html = normalFence(tokens, index, options, env, self);
      const attr = srcAttr(token, env);
      return attr ? html.replace("<pre>", "<pre" + attr + ">") : html;
    }
    return '<div class="diagram"' + srcAttr(token, env) + '><pre>' + md.utils.escapeHtml(token.content) + '</pre></div>\n';
  };
  const normalCodeBlock = md.renderer.rules.code_block;
  md.renderer.rules.code_block = (tokens, index, options, env, self) => {
    const html = normalCodeBlock(tokens, index, options, env, self);
    const attr = srcAttr(tokens[index], env);
    return attr ? html.replace("<pre>", "<pre" + attr + ">") : html;
  };
  md.renderer.rules.table_open = (tokens, index, options, env) => {
    const tok = tokens[index];
    const base = env.lineOffset || 0;
    const attr = tok.map ? ' data-table-src="' + (tok.map[0] + base) + ":" + (tok.map[1] + base) + '"' : "";
    return '<div class="table-scroll"' + attr + '><table>\n';
  };
  md.renderer.rules.table_close = () => '</table></div>\n';

  let revision = 0, library, work = Promise.resolve();
  let currentMarkdown = "", currentTheme = null, currentDirectPan = false, currentEditable = false, currentImageBase = "";
  let hasRendered = false, hasDiagrams = false;
  let hasCrlf = false, isAscii = null, lineStarts = null, lineByteStarts = null, activeEdit = null;
  let pendingMarkFlips = null;

  // Batch 1-char checkbox flips lazily so rapid toggling avoids copying/flattening a 128 KiB string.
  function flushMarkFlips() {
    if (!pendingMarkFlips || pendingMarkFlips.size === 0) return;
    const entries = Array.from(pendingMarkFlips.entries()).sort((a, b) => a[0] - b[0]);
    pendingMarkFlips.clear();
    let out = "", pos = 0;
    for (let i = 0; i < entries.length; i++) {
      const [idx, ch] = entries[i];
      out += currentMarkdown.slice(pos, idx) + ch;
      pos = idx + 1;
    }
    currentMarkdown = out + currentMarkdown.slice(pos);
  }

  function detectCrlf(source) {
    const lf = source.indexOf("\n");
    return lf > 0 && source.charCodeAt(lf - 1) === 13;
  }

  // Lazy line-start + cumulative UTF-8 byte index built only on first user edit/toggle;
  // zero bytes while reading, O(1) line->byte lookup for every checkbox toggle and block edit.
  // Pure-ASCII documents use a single SIMD indexOf("\n") pass and share one Int32Array (50% RAM).
  function ensureLineIndex() {
    if (lineStarts) return;
    const str = currentMarkdown;
    const len = str.length;
    if (isAscii === null) isAscii = !/[^\x00-\x7f]/.test(str);
    let count = 2;
    for (let pos = str.indexOf("\n"); pos !== -1; pos = str.indexOf("\n", pos + 1)) count++;
    const starts = new Int32Array(count);
    starts[0] = 0;
    if (isAscii) {
      let idx = 1;
      for (let pos = str.indexOf("\n"); pos !== -1; pos = str.indexOf("\n", pos + 1)) starts[idx++] = pos + 1;
      starts[idx] = len;
      lineStarts = starts;
      lineByteStarts = starts;
      return;
    }
    const bytes = new Int32Array(count);
    bytes[0] = 0;
    let idx = 1, bytePos = 0;
    for (let i = 0; i < len; i++) {
      const c = str.charCodeAt(i);
      if (c < 0x80) {
        bytePos += 1;
        if (c === 10) {
          starts[idx] = i + 1;
          bytes[idx] = bytePos;
          idx++;
        }
      } else if (c < 0x800) {
        bytePos += 2;
      } else if (c >= 0xd800 && c <= 0xdbff && i + 1 < len) {
        bytePos += 4;
        i++;
      } else {
        bytePos += 3;
      }
    }
    starts[idx] = len;
    bytes[idx] = bytePos;
    lineStarts = starts;
    lineByteStarts = bytes;
  }

  // Allocation-free UTF-8 byte length of str[start..end).
  function utf8ByteLengthRange(str, start, end) {
    if (isAscii === true) return end - start;
    let bytes = 0;
    for (let i = start; i < end; i++) {
      const c = str.charCodeAt(i);
      if (c < 0x80) bytes += 1;
      else if (c < 0x800) bytes += 2;
      else if (c >= 0xd800 && c <= 0xdbff && i + 1 < end) { bytes += 4; i++; }
      else bytes += 3;
    }
    return bytes;
  }
  const utf8ByteLength = (str, end = str.length) => {
    let bytes = 0;
    for (let i = 0; i < end; i++) {
      const c = str.charCodeAt(i);
      if (c < 0x80) bytes += 1;
      else if (c < 0x800) bytes += 2;
      else if (c >= 0xd800 && c <= 0xdbff && i + 1 < end) { bytes += 4; i++; }
      else bytes += 3;
    }
    return bytes;
  };

  // Zero-allocation scanner for "[ ]"/"[x]"/"[X]" after repeated blockquote/list prefixes.
  function findTaskMarkIndex(source, start, end) {
    let i = start;
    let sawList = false;
    while (i < end) {
      let sp = i;
      while (sp < end && (source.charCodeAt(sp) === 32 || source.charCodeAt(sp) === 9)) sp++;
      if (sp >= end) return -1;
      const c = source.charCodeAt(sp);
      if (c === 62) { // '>'
        i = sp + 1;
        if (i < end && (source.charCodeAt(i) === 32 || source.charCodeAt(i) === 9)) i++;
        continue;
      }
      if ((c === 45 || c === 42 || c === 43) && sp + 1 < end &&
          (source.charCodeAt(sp + 1) === 32 || source.charCodeAt(sp + 1) === 9)) { // '-', '*', '+'
        i = sp + 2;
        while (i < end && (source.charCodeAt(i) === 32 || source.charCodeAt(i) === 9)) i++;
        sawList = true;
        continue;
      }
      if (c >= 48 && c <= 57) { // '0'..'9'
        let d = sp;
        while (d < end && d - sp < 9 && source.charCodeAt(d) >= 48 && source.charCodeAt(d) <= 57) d++;
        if (d < end && (source.charCodeAt(d) === 46 || source.charCodeAt(d) === 41) && d + 1 < end &&
            (source.charCodeAt(d + 1) === 32 || source.charCodeAt(d + 1) === 9)) {
          i = d + 2;
          while (i < end && (source.charCodeAt(i) === 32 || source.charCodeAt(i) === 9)) i++;
          sawList = true;
          continue;
        }
      }
      if (sawList && c === 91 && sp + 2 < end && source.charCodeAt(sp + 2) === 93) {
        const mark = source.charCodeAt(sp + 1);
        if (mark !== 32 && mark !== 120 && mark !== 88) return -1;
        if (sp + 3 === end) return sp + 1;
        const after = source.charCodeAt(sp + 3);
        return (after === 32 || after === 9 || after === 10 || after === 13) ? sp + 1 : -1;
      }
      return -1;
    }
    return -1;
  }

  // Zero-allocation scanner for the occ-th "[ ]"/"[x]"/"[X]" on a table row, skipping code spans & escapes.
  function findTableTaskMarkIndex(source, start, end, occ) {
    let i = start;
    let seen = 0;
    while (i < end) {
      const c = source.charCodeAt(i);
      if (c === 92 && i + 1 < end) { i += 2; continue; } // backslash escape
      if (c === 96) { // backtick code span
        let ticks = 1;
        while (i + ticks < end && source.charCodeAt(i + ticks) === 96) ticks++;
        let j = i + ticks;
        let found = -1;
        while (j < end) {
          if (source.charCodeAt(j) === 96) {
            let closeTicks = 1;
            while (j + closeTicks < end && source.charCodeAt(j + closeTicks) === 96) closeTicks++;
            if (closeTicks === ticks) { found = j + closeTicks; break; }
            j += closeTicks;
          } else {
            j++;
          }
        }
        i = found >= 0 ? found : i + ticks;
        continue;
      }
      if (c === 91 && i + 2 < end && source.charCodeAt(i + 2) === 93) {
        const mark = source.charCodeAt(i + 1);
        if ((mark === 32 || mark === 120 || mark === 88) &&
            (i === start || isTableBoxBefore(source.charCodeAt(i - 1))) &&
            (i + 3 === end || isTableBoxAfter(source.charCodeAt(i + 3)))) {
          if (seen === occ) return i + 1;
          seen++;
          i += 3;
          continue;
        }
      }
      i++;
    }
    return -1;
  }

  function hostCanEdit() {
    return !!(window.slateHost?.replace || window.webkit?.messageHandlers?.slateEdit);
  }

  function notifyEdit(byteOffset, eraseBytes, insertedText, coalesce) {
    if (window.slateHost && typeof window.slateHost.replace === "function") {
      window.slateHost.replace(byteOffset, eraseBytes, insertedText, !!coalesce);
    } else if (window.webkit?.messageHandlers?.slateEdit) {
      window.webkit.messageHandlers.slateEdit.postMessage({
        offset: byteOffset,
        erase: eraseBytes,
        text: insertedText,
        coalesce: !!coalesce
      });
    }
  }

  function loadDiagrams() {
    if (!library) library = new Promise((resolve, reject) => {
      const script = document.createElement("script");
      script.src = "vendor/mermaid.min.js";
      script.onload = () => resolve(window.mermaid);
      script.onerror = () => { library = null; reject(new Error("Diagram renderer unavailable")); };
      document.head.appendChild(script);
    });
    return library;
  }

  function fallback(box, source, message) {
    const detail = document.createElement("details");
    const label = document.createElement("summary");
    const code = document.createElement("pre");
    label.textContent = message;
    code.textContent = source;
    detail.append(label, code);
    box.replaceChildren(detail);
  }

  const rootSize = () => parseFloat(getComputedStyle(document.documentElement).fontSize) || 16;

  // Mermaid reads ";" as a statement separator, so "A->>B: x; then y" fails to
  // parse. In a sequence diagram, escape it as Mermaid's "#59;" entity inside
  // message and note text only (after the first ":"), keeping existing entities.
  const arrow = /(<<)?--?(>>|>|x|\))/;
  const note = /^\s*note\s+(left\s+of|right\s+of|over)\s/i;
  function lenientSequence(source) {
    const lines = source.split("\n");
    const first = lines.find(line => line.trim());
    if (!first || !/^\s*sequenceDiagram\s*$/.test(first) || !source.includes(";")) return source;
    return lines.map(line => {
      const colon = line.indexOf(":");
      if (colon < 0 || !line.includes(";", colon) || /^\s*%%/.test(line)) return line;
      const head = line.slice(0, colon);
      if (!note.test(head) && !arrow.test(head)) return line;
      return head + line.slice(colon).replace(/#\w+;|;/g, match => match === ";" ? "#59;" : match);
    }).join("\n");
  }

  // Zoom and pan. One set of listeners on the document container serves every
  // diagram, so replacing the document leaves nothing behind; nothing runs while idle.
  const MIN_ZOOM = 0.25, MAX_ZOOM = 4, STEP = 1.25;
  const zooms = new WeakMap();
  const clampZoom = scale => Math.min(MAX_ZOOM, Math.max(MIN_ZOOM, scale));
  let drag = null, gesture = null, directDrag = null, frame = 0, queued = null;

  function zoomable(box, directPan) {
    const image = box.querySelector("svg");
    const size = image?.viewBox?.baseVal;
    if (!size || !(size.width > 0 && size.height > 0)) return;
    image.removeAttribute("width");
    image.removeAttribute("height");
    image.style.maxWidth = "none";
    const view = document.createElement("div");
    view.className = "diagram-view";
    view.append(image);
    view.addEventListener("wheel", wheel, {passive: false});
    const tools = document.createElement("div");
    tools.className = "diagram-tools";
    tools.setAttribute("role", "toolbar");
    tools.setAttribute("aria-label", "Diagram zoom");
    const controls = [["out", "−", "Zoom out"], ["in", "+", "Zoom in"],
                      ["fit", "Fit", "Fit to width"], ["reset", "100%", "Reset zoom to 100%"]];
    let resetButton = null;
    for (const [action, text, label] of controls) {
      const button = document.createElement("button");
      button.type = "button";
      button.dataset.zoom = action;
      button.textContent = text;
      button.title = label;
      button.setAttribute("aria-label", label);
      tools.append(button);
      if (action === "reset") resetButton = button;
    }
    if (currentEditable && box.dataset.src) {
      const editBtn = document.createElement("button");
      editBtn.type = "button";
      editBtn.dataset.editDiagram = "1";
      editBtn.textContent = "Edit";
      editBtn.title = "Edit diagram source";
      editBtn.setAttribute("aria-label", "Edit diagram source");
      tools.append(editBtn);
    }
    box.replaceChildren(view, tools);
    const state = {image, width: size.width, height: size.height, scale: 1, label: resetButton, directPan, x: 0, y: 0};
    zooms.set(view, state);
    if (directPan) {
      view.classList.add("direct-pan");
      view.style.height = `min(${Math.max(120, size.height)}px, 55vh)`;
      setZoom(view, 1);
      return;
    }
    // Natural size when it fits; otherwise fit to width, but never so small that
    // labels drop under 10px. Then the user pans.
    const room = view.clientWidth;
    let scale = 1;
    if (room > 0 && state.width > room)
      scale = Math.min(1, Math.max(room / state.width, 10 / rootSize()));
    setZoom(view, scale);
  }

  // Resize the SVG itself (text stays vector-crisp, scroll extents stay right) and
  // keep the content under (x, y) in place when a point is given.
  function setZoom(view, scale, x, y) {
    const state = zooms.get(view);
    if (!state) return;
    scale = clampZoom(scale);
    const image = state.image, anchored = Number.isFinite(x) && Number.isFinite(y);
    const before = anchored && image.getBoundingClientRect();
    image.style.width = state.width * scale + "px";
    image.style.height = state.height * scale + "px";
    state.scale = scale;
    if (anchored && before.width > 0 && before.height > 0) {
      const after = image.getBoundingClientRect();
      const dx = after.left + (x - before.left) / before.width * after.width - x;
      const dy = after.top + (y - before.top) / before.height * after.height - y;
      if (state.directPan) panViewport(view, state.x - dx, state.y - dy);
      else { view.scrollLeft += dx; view.scrollTop += dy; }
    }
    if (state.directPan && !anchored) panViewport(view, state.x, state.y);
    view.dataset.scale = String(scale);
    state.label.textContent = Math.round(scale * 100) + "%";
    view.classList.toggle("pannable", pannable(view));
  }
  const pannable = view => view.scrollWidth > view.clientWidth + 1 || view.scrollHeight > view.clientHeight + 1;

  function panViewport(view, x, y) {
    const state = zooms.get(view);
    const offset = (position, content, room) => {
      const visible = Math.min(48, content / 2, room / 2);
      return Math.max(visible - content, Math.min(room - visible, position));
    };
    state.x = offset(x, state.width * state.scale, view.clientWidth);
    state.y = offset(y, state.height * state.scale, view.clientHeight);
    state.image.style.transform = `translate(${state.x}px, ${state.y}px)`;
  }

  // Coalesce pinch and wheel input to one resize per frame, only while it arrives.
  function queueZoom(view, scale, x, y) {
    queued = {view, scale: clampZoom(scale), x, y};
    if (!frame) frame = requestAnimationFrame(() => {
      const next = queued;
      frame = 0;
      queued = null;
      if (next?.view.isConnected) setZoom(next.view, next.scale, next.x, next.y);
    });
  }
  const pendingScale = (view, state) => queued?.view === view ? queued.scale : state.scale;
  const viewAt = target => target?.closest?.(".diagram-view");

  function zoomControl(button) {
    const view = button.closest(".diagram")?.querySelector(".diagram-view");
    const state = view && zooms.get(view);
    if (!state) return;
    const action = button.dataset.zoom;
    let scale = 1;
    if (action === "in" || action === "out") {
      scale = action === "in" ? state.scale * STEP : state.scale / STEP;
      if (Math.abs(scale - 1) < 0.04) scale = 1;
    } else if (action === "fit") {
      scale = view.clientWidth > 0 ? view.clientWidth / state.width : state.scale;
    }
    const rect = view.getBoundingClientRect();
    if (state.directPan) {
      if (action === "fit" || action === "reset") {
        setZoom(view, scale);
        panViewport(view, 0, 0);
      } else {
        const visibleCenter = (offset, content, room) => (Math.max(0, offset) + Math.min(room, offset + content)) / 2;
        setZoom(view, scale, rect.left + visibleCenter(state.x, state.width * state.scale, rect.width),
          rect.top + visibleCenter(state.y, state.height * state.scale, rect.height));
      }
      return;
    }
    setZoom(view, scale, rect.left + rect.width / 2, rect.top + rect.height / 2);
  }

  // A trackpad pinch arrives as ctrl+wheel; a plain wheel or two-finger scroll
  // is left alone so it scrolls the box or the page as usual. Bound per diagram
  // (and dropped with it) so the rest of the page keeps passive, fast scrolling.
  function wheel(event) {
    if (!event.ctrlKey) return;
    const view = event.currentTarget, state = zooms.get(view);
    if (!state) return;
    event.preventDefault();
    if (gesture) return;
    const delta = event.deltaY * (event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? 400 : 1);
    const factor = Math.exp(-Math.max(-25, Math.min(25, delta)) / 100);
    queueZoom(view, pendingScale(view, state) * factor, event.clientX, event.clientY);
  }
  // Safari's pinch gestures (iOS touch; macOS alongside ctrl+wheel).
  output.addEventListener("gesturestart", event => {
    const view = viewAt(event.target), state = view && zooms.get(view);
    if (!state) return;
    event.preventDefault();
    gesture = {view, base: state.scale};
  }, {passive: false});
  output.addEventListener("gesturechange", event => {
    if (!gesture) return;
    event.preventDefault();
    queueZoom(gesture.view, gesture.base * event.scale, event.clientX, event.clientY);
  }, {passive: false});
  output.addEventListener("gestureend", () => { gesture = null; });

  function pointerCenter(points) {
    const [a, b] = points.values();
    return b ? {x: (a.x + b.x) / 2, y: (a.y + b.y) / 2, distance: Math.hypot(a.x - b.x, a.y - b.y)} : a;
  }

  // Android captures touch and mouse in the diagram. Other previews retain native touch scrolling.
  output.addEventListener("pointerdown", event => {
    if (event.button !== 0) return;
    const view = viewAt(event.target);
    if (!view || !zooms.has(view)) return;
    if (zooms.get(view).directPan) {
      if (directDrag && (directDrag.view !== view || directDrag.points.size >= 2)) return;
      if (!directDrag) directDrag = {view, points: new Map()};
      directDrag.points.set(event.pointerId, {x: event.clientX, y: event.clientY});
      view.setPointerCapture(event.pointerId);
      view.classList.add("dragging");
      event.preventDefault();
      return;
    }
    if (event.pointerType === "touch") return;
    const canPan = pannable(view);
    view.classList.toggle("pannable", canPan);
    if (!canPan) return;
    drag = {view, id: event.pointerId, x: event.clientX, y: event.clientY, left: view.scrollLeft, top: view.scrollTop};
    view.setPointerCapture(event.pointerId);
    view.classList.add("dragging");
    event.preventDefault();
  });
  output.addEventListener("pointermove", event => {
    if (directDrag?.points.has(event.pointerId)) {
      const {view, points} = directDrag;
      const state = zooms.get(view), before = pointerCenter(points);
      points.set(event.pointerId, {x: event.clientX, y: event.clientY});
      const after = pointerCenter(points);
      if (before.distance > 0 && after.distance > 0)
        setZoom(view, state.scale * after.distance / before.distance, before.x, before.y);
      panViewport(view, state.x + after.x - before.x, state.y + after.y - before.y);
      return;
    }
    if (drag?.id !== event.pointerId) return;
    drag.view.scrollLeft = drag.left - (event.clientX - drag.x);
    drag.view.scrollTop = drag.top - (event.clientY - drag.y);
  });
  const endDrag = event => {
    if (directDrag?.points.delete(event.pointerId)) {
      if (!directDrag.points.size) {
        directDrag.view.classList.remove("dragging");
        directDrag = null;
      }
      return;
    }
    if (drag?.id !== event.pointerId) return;
    drag.view.classList.remove("dragging");
    drag = null;
  };
  for (const type of ["pointerup", "pointercancel", "lostpointercapture"]) output.addEventListener(type, endDrag);
  output.addEventListener("dblclick", event => {
    const view = viewAt(event.target);
    if (!view || !zooms.has(view)) return;
    event.preventDefault();
    setZoom(view, 1, event.clientX, event.clientY);
  });

  async function diagrams(boxes, theme, version, directPan) {
    if (version !== revision) return;
    const api = await loadDiagrams();
    if (version !== revision) return;
    const px = rootSize();
    api.initialize({
      startOnLoad: false, securityLevel: "strict", theme: "base", look: "classic",
      htmlLabels: false, maxTextSize: 16384, maxEdges: 200, suppressErrorRendering: true,
      // Labels in the document's font at its text size, not Mermaid's fixed 16px.
      fontSize: px, sequence: {actorFontSize: px, messageFontSize: px, noteFontSize: px},
      themeVariables: {
        fontSize: px + "px", fontFamily: getComputedStyle(document.body).fontFamily,
        darkMode: theme.dark, background: "transparent", primaryColor: theme.surface,
        primaryTextColor: theme.text, primaryBorderColor: theme.accent, lineColor: theme.muted,
        textColor: theme.text, secondaryColor: theme.surface, tertiaryColor: theme.surface,
        actorBkg: theme.surface, actorBorder: theme.accent, actorTextColor: theme.text,
        actorLineColor: theme.muted, signalColor: theme.muted, signalTextColor: theme.text,
        edgeLabelBackground: theme.background, noteBkgColor: theme.surface, noteTextColor: theme.text
      }
    });
    for (const [i, box] of boxes.entries()) {
      if (version !== revision) return;
      const source = box.textContent;
      if (i >= 8 || source.length > 16384) {
        fallback(box, source, "Show diagram source");
        continue;
      }
      try {
        const {svg} = await api.render("slate-diagram-" + version + "-" + i, lenientSequence(source));
        if (version !== revision) continue;
        box.innerHTML = svg;
        zoomable(box, directPan);
      } catch (error) {
        const reason = error && error.message ? String(error.message).split("\n")[0].slice(0, 160) : "";
        if (version === revision) fallback(box, source, "Could not render diagram" + (reason ? ": " + reason : ""));
      }
    }
  }

  // Browsers don't break after "/" or "." so a path, URL or slash list in a table
  // cell sets its column's minimum width. Mark break points after those separators
  // inside long tokens only; ordinary words still never split, and <wbr> isn't copied.
  const longToken = /\S{16,}/g;
  const afterSeparator = /(?<=[\/._?&=#])(?=[^\s\/._?&=#])/;
  function breakLongTokens(scope) {
    const walker = document.createTreeWalker(scope, NodeFilter.SHOW_TEXT);
    const targets = [];
    for (let node = walker.nextNode(); node; node = walker.nextNode()) {
      longToken.lastIndex = 0;
      if (longToken.test(node.data)) targets.push(node);
    }
    for (const node of targets) {
      const text = node.data, pieces = document.createDocumentFragment();
      let last = 0;
      for (const match of text.matchAll(longToken)) {
        pieces.append(text.slice(last, match.index));
        match[0].split(afterSeparator).forEach((part, i) => {
          if (i) pieces.append(document.createElement("wbr"));
          pieces.append(part);
        });
        last = match.index + match[0].length;
      }
      pieces.append(text.slice(last));
      node.replaceWith(pieces);
    }
  }

  // --- Interactive checklists & surgical block-level inline editing ---
  function sizeTextarea(textarea) {
    textarea.style.height = "auto";
    textarea.style.height = Math.max(36, textarea.scrollHeight) + "px";
  }

  function flushActiveEditMarkdown(edit) {
    if (!edit || !edit.dirtyMarkdown) return;
    currentMarkdown = currentMarkdown.slice(0, edit.srcStart) + edit.synced + currentMarkdown.slice(edit.srcEnd);
    edit.srcEnd = edit.srcStart + edit.synced.length;
    edit.dirtyMarkdown = false;
    if (lineStarts && !edit.appendMode && countLines(edit.synced) === (edit.endLine - edit.startLine)) {
      const cd = edit.charDelta, bd = edit.byteDelta;
      if (cd) for (let i = edit.endLine; i < lineStarts.length; i++) lineStarts[i] += cd;
      if (bd && lineByteStarts !== lineStarts) {
        for (let i = edit.endLine; i < lineByteStarts.length; i++) lineByteStarts[i] += bd;
      }
    } else {
      lineStarts = null;
      lineByteStarts = null;
    }
    edit.charDelta = 0;
    edit.byteDelta = 0;
  }

  function syncActiveEdit() {
    if (!activeEdit) return;
    let wire;
    if (activeEdit.kind === "table") {
      syncCurrentCellToTable(activeEdit);
      wire = serializeMarkdownTable(activeEdit.table, hasCrlf);
    } else {
      let text = activeEdit.textarea.value;
      if (hasCrlf) text = text.replace(/\r?\n/g, "\r\n");
      wire = activeEdit.appendMode && text.length ? activeEdit.appendPrefix + text : text;
    }
    const prev = activeEdit.synced;
    if (wire === prev) return;
    let prefix = 0;
    const minLen = Math.min(prev.length, wire.length);
    while (prefix < minLen && prev.charCodeAt(prefix) === wire.charCodeAt(prefix)) prefix++;
    let suffix = 0;
    while (suffix < minLen - prefix &&
           prev.charCodeAt(prev.length - 1 - suffix) === wire.charCodeAt(wire.length - 1 - suffix)) suffix++;
    // Never split a UTF-16 surrogate pair across the edit boundary.
    if (prefix > 0 && (prev.charCodeAt(prefix - 1) & 0xfc00) === 0xd800) prefix--;
    if (suffix > 0 && (prev.charCodeAt(prev.length - suffix) & 0xfc00) === 0xdc00) suffix--;
    const eraseStr = prev.slice(prefix, prev.length - suffix);
    const insertStr = wire.slice(prefix, wire.length - suffix);
    const byteOffset = activeEdit.srcStartBytes + utf8ByteLength(prev, prefix);
    const eraseBytes = utf8ByteLength(eraseStr);
    const insertBytes = utf8ByteLength(insertStr);
    if (isAscii === true && insertBytes !== insertStr.length) {
      isAscii = false;
      lineStarts = null;
      lineByteStarts = null;
    }
    activeEdit.synced = wire;
    activeEdit.dirtyMarkdown = true;
    activeEdit.charDelta += insertStr.length - eraseStr.length;
    activeEdit.byteDelta += insertBytes - eraseBytes;
    notifyEdit(byteOffset, eraseBytes, insertStr, eraseBytes === 0 && insertStr.length <= 4);
  }

  function shiftLineAttrsAfter(node, thresholdLine, delta) {
    if (!delta) return;
    const all = output.querySelectorAll("[data-src],[data-table-src],[data-task-line]");
    for (let i = 0; i < all.length; i++) {
      const el = all[i];
      if (el.dataset.src) {
        const colon = el.dataset.src.indexOf(":");
        const s = Number(el.dataset.src.slice(0, colon));
        const e = Number(el.dataset.src.slice(colon + 1));
        if (s >= thresholdLine) el.dataset.src = (s + delta) + ":" + (e + delta);
      }
      if (el.dataset.tableSrc) {
        const colon = el.dataset.tableSrc.indexOf(":");
        const s = Number(el.dataset.tableSrc.slice(0, colon));
        const e = Number(el.dataset.tableSrc.slice(colon + 1));
        if (s >= thresholdLine) el.dataset.tableSrc = (s + delta) + ":" + (e + delta);
      }
      if (el.dataset.taskLine !== undefined) {
        const l = Number(el.dataset.taskLine);
        if (l >= thresholdLine) el.dataset.taskLine = String(l + delta);
      }
    }
  }

  // --- Structured Markdown table parser/serializer and live full-table editor ---
  function splitTableRow(line) {
    let s = line.trim();
    if (s.startsWith("|")) s = s.slice(1);
    if (s.endsWith("|")) {
      let backslashes = 0;
      for (let k = s.length - 2; k >= 0 && s.charCodeAt(k) === 92; k--) backslashes++;
      if ((backslashes & 1) === 0) s = s.slice(0, -1);
    }
    const cells = [];
    let start = 0;
    let i = 0;
    const len = s.length;
    while (i < len) {
      const c = s.charCodeAt(i);
      if (c === 92 && i + 1 < len) { i += 2; continue; }
      if (c === 96) {
        let ticks = 1;
        while (i + ticks < len && s.charCodeAt(i + ticks) === 96) ticks++;
        let j = i + ticks, found = -1;
        while (j < len) {
          if (s.charCodeAt(j) === 96) {
            let ct = 1;
            while (j + ct < len && s.charCodeAt(j + ct) === 96) ct++;
            if (ct === ticks) { found = j + ct; break; }
            j += ct;
          } else j++;
        }
        i = found >= 0 ? found : i + ticks;
        continue;
      }
      if (c === 124) {
        cells.push(s.slice(start, i).trim());
        start = i + 1;
      }
      i++;
    }
    cells.push(s.slice(start).trim());
    return cells;
  }

  function sanitizeTableCell(text) {
    const clean = text.replace(/\r?\n/g, " ").trim();
    let out = "", i = 0, len = clean.length;
    while (i < len) {
      const c = clean.charCodeAt(i);
      if (c === 92 && i + 1 < len) { out += clean.slice(i, i + 2); i += 2; continue; }
      if (c === 96) {
        let ticks = 1;
        while (i + ticks < len && clean.charCodeAt(i + ticks) === 96) ticks++;
        let j = i + ticks, found = -1;
        while (j < len) {
          if (clean.charCodeAt(j) === 96) {
            let ct = 1;
            while (j + ct < len && clean.charCodeAt(j + ct) === 96) ct++;
            if (ct === ticks) { found = j + ct; break; }
            j += ct;
          } else j++;
        }
        if (found >= 0) { out += clean.slice(i, found); i = found; continue; }
      }
      if (c === 124) out += "\\|";
      else out += clean[i];
      i++;
    }
    return out;
  }

  function normalizeSeparator(cell) {
    const t = (cell || "").trim();
    const left = t.startsWith(":");
    const right = t.endsWith(":");
    if (left && right) return ":---:";
    if (left) return ":---";
    if (right) return "---:";
    return "---";
  }

  function parseMarkdownTable(raw) {
    const lines = raw.split(/\r?\n/);
    if (lines.length < 2) return null;
    const prefixMatch = lines[0].match(/^([ \t>]*(?:>[ \t]?)*)/);
    let prefix = prefixMatch ? prefixMatch[1] : "";
    if (prefix) {
      for (let i = 1; i < lines.length; i++) {
        if (!lines[i].startsWith(prefix)) { prefix = ""; break; }
      }
    }
    const stripped = prefix ? lines.map(l => l.slice(prefix.length)) : lines;
    const headers = splitTableRow(stripped[0]);
    const sep = splitTableRow(stripped[1]);
    const rows = [];
    let cols = Math.max(1, headers.length, sep.length);
    for (let i = 2; i < stripped.length; i++) {
      if (!stripped[i].trim()) continue;
      const cells = splitTableRow(stripped[i]);
      if (cells.length > cols) cols = cells.length;
      rows.push(cells);
    }
    while (headers.length < cols) headers.push("");
    const alignments = [];
    for (let c = 0; c < cols; c++) alignments.push(normalizeSeparator(sep[c]));
    for (const r of rows) while (r.length < cols) r.push("");
    return {prefix, headers, alignments, rows};
  }

  function serializeMarkdownTable(table, crlf) {
    const nl = crlf ? "\r\n" : "\n";
    const formatRow = cells => table.prefix + "| " + cells.map(sanitizeTableCell).join(" | ") + " |";
    const out = [
      formatRow(table.headers),
      table.prefix + "| " + table.alignments.join(" | ") + " |"
    ];
    for (const r of table.rows) out.push(formatRow(r));
    return out.join(nl);
  }

  function syncCurrentCellToTable(edit) {
    if (!edit || edit.kind !== "table" || !edit.textarea) return;
    const val = edit.textarea.value;
    if (edit.rowIdx < 0) edit.table.headers[edit.colIdx] = val;
    else if (edit.rowIdx < edit.table.rows.length) edit.table.rows[edit.rowIdx][edit.colIdx] = val;
  }

  function getTableCellElement(tableWrap, rowIdx, colIdx) {
    const tableEl = tableWrap.querySelector("table");
    if (!tableEl) return null;
    if (rowIdx < 0) {
      const tr = tableEl.querySelector("thead tr");
      return tr ? tr.children[colIdx] || null : null;
    }
    const trs = tableEl.querySelectorAll("tbody tr");
    const tr = trs[rowIdx];
    return tr ? tr.children[colIdx] || null : null;
  }

  function restoreTableCellDom(edit) {
    if (!edit || edit.kind !== "table" || !edit.cellEl) return;
    syncCurrentCellToTable(edit);
    const val = edit.rowIdx < 0 ? edit.table.headers[edit.colIdx] : edit.table.rows[edit.rowIdx][edit.colIdx];
    const lineNum = edit.startLine + (edit.rowIdx < 0 ? 0 : edit.rowIdx + 2);
    const env = {lineOffset: lineNum, editable: currentEditable, imageBase: currentImageBase};
    edit.cellEl.innerHTML = md.renderInline(val || "", env);
    edit.cellEl.classList.remove("editing-cell");
    edit.cellEl = null;
    edit.textarea = null;
  }

  function updateTableToolbarState(edit) {
    if (!edit?.tools) return;
    const delRow = edit.tools.querySelector('[data-table-action="del-row"]');
    const delCol = edit.tools.querySelector('[data-table-action="del-col"]');
    if (delRow) delRow.disabled = edit.rowIdx < 0 || edit.table.rows.length === 0;
    if (delCol) delCol.disabled = edit.table.headers.length <= 1;
  }

  function mountTableCellEditor(edit, rowIdx, colIdx) {
    if (edit.cellEl) restoreTableCellDom(edit);
    const cols = edit.table.headers.length;
    colIdx = Math.max(0, Math.min(cols - 1, colIdx));
    rowIdx = Math.max(-1, Math.min(edit.table.rows.length - 1, rowIdx));
    const cellEl = getTableCellElement(edit.tableWrap, rowIdx, colIdx);
    if (!cellEl) return;
    edit.rowIdx = rowIdx;
    edit.colIdx = colIdx;
    edit.cellEl = cellEl;
    const val = rowIdx < 0 ? edit.table.headers[colIdx] : edit.table.rows[rowIdx][colIdx];
    const textarea = document.createElement("textarea");
    textarea.className = "inline-editor cell-editor";
    textarea.rows = 1;
    textarea.spellcheck = false;
    textarea.setAttribute("aria-label", rowIdx < 0 ? "Edit table header" : "Edit table cell");
    textarea.value = val || "";
    edit.textarea = textarea;
    cellEl.classList.add("editing-cell");
    cellEl.replaceChildren(textarea);
    sizeTextarea(textarea);
    updateTableToolbarState(edit);
    textarea.focus();
    textarea.setSelectionRange(textarea.value.length, textarea.value.length);

    textarea.addEventListener("input", () => {
      sizeTextarea(textarea);
      syncActiveEdit();
    });
    textarea.addEventListener("keydown", event => {
      if (event.key === "Escape" || ((event.ctrlKey || event.metaKey) && event.key === "Enter")) {
        event.preventDefault();
        commitEdit();
      } else if (event.key === "Tab") {
        event.preventDefault();
        const totalCols = edit.table.headers.length;
        let nr = edit.rowIdx, nc = edit.colIdx + (event.shiftKey ? -1 : 1);
        if (nc >= totalCols) { nc = 0; nr++; }
        else if (nc < 0) { nc = totalCols - 1; nr--; }
        if (nr >= edit.table.rows.length) {
          addTableRow(edit, edit.table.rows.length, 0);
        } else if (nr >= -1) {
          mountTableCellEditor(edit, nr, nc);
        }
      } else if (event.key === "Enter" && !event.shiftKey) {
        event.preventDefault();
        if (edit.rowIdx + 1 < edit.table.rows.length) {
          mountTableCellEditor(edit, edit.rowIdx + 1, edit.colIdx);
        } else {
          addTableRow(edit, edit.table.rows.length, edit.colIdx);
        }
      }
    });
    textarea.addEventListener("blur", () => {
      queueMicrotask(() => {
        if (activeEdit === edit && edit.textarea === textarea && document.activeElement !== textarea) {
          commitEdit();
        }
      });
    });
  }

  function rebuildTableDom(edit) {
    const tableEl = edit.tableWrap.querySelector("table");
    if (!tableEl) return;
    const thead = document.createElement("thead");
    const htr = document.createElement("tr");
    for (let c = 0; c < edit.table.headers.length; c++) {
      const th = document.createElement("th");
      th.innerHTML = md.renderInline(edit.table.headers[c] || "", {editable: currentEditable, imageBase: currentImageBase});
      htr.append(th);
    }
    thead.append(htr);
    const tbody = document.createElement("tbody");
    for (let r = 0; r < edit.table.rows.length; r++) {
      const tr = document.createElement("tr");
      for (let c = 0; c < edit.table.headers.length; c++) {
        const td = document.createElement("td");
        td.innerHTML = md.renderInline(edit.table.rows[r][c] || "", {editable: currentEditable, imageBase: currentImageBase});
        tr.append(td);
      }
      tbody.append(tr);
    }
    tableEl.replaceChildren(thead, tbody);
    edit.cellEl = null;
    edit.textarea = null;
  }

  function addTableRow(edit, insertAt, focusCol) {
    syncCurrentCellToTable(edit);
    const blank = new Array(edit.table.headers.length).fill("");
    edit.table.rows.splice(insertAt, 0, blank);
    rebuildTableDom(edit);
    syncActiveEdit();
    mountTableCellEditor(edit, insertAt, focusCol);
  }

  function deleteTableRow(edit) {
    if (edit.rowIdx < 0 || edit.table.rows.length === 0) return;
    syncCurrentCellToTable(edit);
    edit.table.rows.splice(edit.rowIdx, 1);
    const nextRow = Math.min(edit.rowIdx, edit.table.rows.length - 1);
    rebuildTableDom(edit);
    syncActiveEdit();
    mountTableCellEditor(edit, nextRow, edit.colIdx);
  }

  function addTableColumn(edit) {
    syncCurrentCellToTable(edit);
    const at = edit.colIdx + 1;
    edit.table.headers.splice(at, 0, "Column " + (edit.table.headers.length + 1));
    edit.table.alignments.splice(at, 0, "---");
    for (const r of edit.table.rows) r.splice(at, 0, "");
    rebuildTableDom(edit);
    syncActiveEdit();
    mountTableCellEditor(edit, edit.rowIdx, at);
  }

  function deleteTableColumn(edit) {
    if (edit.table.headers.length <= 1) return;
    syncCurrentCellToTable(edit);
    const at = edit.colIdx;
    edit.table.headers.splice(at, 1);
    edit.table.alignments.splice(at, 1);
    for (const r of edit.table.rows) r.splice(at, 1);
    const nextCol = Math.min(at, edit.table.headers.length - 1);
    rebuildTableDom(edit);
    syncActiveEdit();
    mountTableCellEditor(edit, edit.rowIdx, nextCol);
  }

  function toggleCellCheckbox(edit) {
    if (!edit.textarea) return;
    const v = edit.textarea.value;
    let next;
    if (/^\[ \]\s?/.test(v)) next = v.replace(/^\[ \]/, "[x]");
    else if (/^\[[xX]\]\s?/.test(v)) next = v.replace(/^\[[xX]\]\s?/, "");
    else next = "[ ] " + v;
    edit.textarea.value = next;
    sizeTextarea(edit.textarea);
    syncActiveEdit();
    edit.textarea.focus();
    edit.textarea.setSelectionRange(next.length, next.length);
  }

  function openTableCellEdit(tableWrap, rowIdx, colIdx) {
    if (!currentEditable) return;
    if (activeEdit && activeEdit.kind === "table" && activeEdit.tableWrap === tableWrap) {
      mountTableCellEditor(activeEdit, rowIdx, colIdx);
      return;
    }
    if (activeEdit) commitEdit();
    flushMarkFlips();
    ensureLineIndex();
    const spec = tableWrap.dataset.tableSrc;
    if (!spec) return;
    const colon = spec.indexOf(":");
    const startLine = Number(spec.slice(0, colon));
    const endLine = Number(spec.slice(colon + 1));
    if (!(startLine >= 0 && endLine > startLine && endLine < lineStarts.length)) return;
    const srcStart = lineStarts[startLine];
    const srcStartBytes = lineByteStarts[startLine];
    let srcEnd = lineStarts[endLine];
    if (srcEnd > srcStart && currentMarkdown.charCodeAt(srcEnd - 1) === 10) srcEnd--;
    if (srcEnd > srcStart && currentMarkdown.charCodeAt(srcEnd - 1) === 13) srcEnd--;
    const raw = currentMarkdown.slice(srcStart, srcEnd);
    if (raw.length > 65536) return;
    const table = parseMarkdownTable(raw);
    if (!table) {
      openInlineEdit(tableWrap, false, spec);
      return;
    }

    const tools = document.createElement("div");
    tools.className = "table-tools";
    tools.setAttribute("role", "toolbar");
    tools.setAttribute("aria-label", "Table editor");
    const buttons = [
      ["add-row", "+ Row", "Add table row"],
      ["del-row", "− Row", "Remove current row"],
      ["add-col", "+ Col", "Add table column"],
      ["del-col", "− Col", "Remove current column"],
      ["checkbox", "☐", "Toggle checkbox in cell"],
      ["raw", "Raw", "Edit full table Markdown"],
      ["done", "Done", "Finish editing table"]
    ];
    for (const [action, label, aria] of buttons) {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.dataset.tableAction = action;
      btn.textContent = label;
      btn.title = aria;
      btn.setAttribute("aria-label", aria);
      tools.append(btn);
    }
    tools.addEventListener("pointerdown", e => { if (e.target.closest("button")) e.preventDefault(); });
    tools.addEventListener("mousedown", e => { if (e.target.closest("button")) e.preventDefault(); });
    tools.addEventListener("click", e => {
      const btn = e.target.closest("button[data-table-action]");
      if (!btn || !activeEdit || activeEdit.kind !== "table") return;
      const action = btn.dataset.tableAction;
      if (action === "add-row") addTableRow(activeEdit, activeEdit.rowIdx < 0 ? 0 : activeEdit.rowIdx + 1, activeEdit.colIdx);
      else if (action === "del-row") deleteTableRow(activeEdit);
      else if (action === "add-col") addTableColumn(activeEdit);
      else if (action === "del-col") deleteTableColumn(activeEdit);
      else if (action === "checkbox") toggleCellCheckbox(activeEdit);
      else if (action === "raw") {
        const lineSpec = activeEdit.startLine + ":" + (activeEdit.startLine + countLines(activeEdit.synced));
        commitEdit();
        const freshWrap = output.querySelector('.table-scroll[data-table-src="' + lineSpec + '"]');
        if (freshWrap) openInlineEdit(freshWrap, false, lineSpec);
      } else if (action === "done") {
        commitEdit();
      }
    });
    tableWrap.after(tools);

    const edit = {
      kind: "table", tableWrap, tools, table,
      blockEl: tableWrap, cellEl: null, textarea: null, wrapper: null, hiddenNodes: null,
      rowIdx, colIdx, startLine, endLine, srcStart, srcEnd, srcStartBytes,
      original: raw, synced: raw, appendMode: false, appendPrefix: "",
      dirtyMarkdown: false, charDelta: 0, byteDelta: 0, committing: false
    };
    activeEdit = edit;
    mountTableCellEditor(edit, rowIdx, colIdx);
  }

  function countLines(text) {
    let lines = 1;
    for (let p = text.indexOf("\n"); p !== -1; p = text.indexOf("\n", p + 1)) lines++;
    return lines;
  }

  function canSurgicalPatch(edit) {
    if (edit.kind === "table" || edit.appendMode || !edit.synced.trim()) return false;
    const el = edit.blockEl;
    const tag = el.tagName;
    if (tag === "TR" || tag === "PRE" || el.classList.contains("diagram") || el.classList.contains("table-scroll")) return false;
    if (tag === "LI") {
      // Only surgically patch top-level list items without nested sublists.
      const list = el.parentElement;
      if (!list || list.parentElement !== output || el.querySelector("ul,ol")) return false;
    } else if (el.parentElement !== output) {
      // Blocks inside <blockquote> or loose <li> re-render cleanly to avoid double-nesting.
      return false;
    }
    const complex = s => s.includes("]:") || s.includes("```") || s.includes("~~~") || s.includes("|");
    return !complex(edit.original) && !complex(edit.synced);
  }

  function restoreEditDom(edit) {
    if (edit.kind === "table") {
      if (edit.tools) edit.tools.remove();
      restoreTableCellDom(edit);
      return;
    }
    if (edit.wrapper) edit.wrapper.remove();
    else edit.textarea.remove();
    if (edit.hiddenNodes) {
      for (const n of edit.hiddenNodes) {
        if (n.nodeType === Node.ELEMENT_NODE) n.hidden = false;
        else if (n._placeholder) n._placeholder.replaceWith(n);
      }
    } else if (edit.blockEl) {
      edit.blockEl.hidden = false;
    }
  }

  function rerenderPreservingScroll() {
    flushMarkFlips();
    const scrollY = window.scrollY;
    const promise = renderDom(currentMarkdown, currentTheme, currentDirectPan, currentEditable, currentImageBase);
    window.scrollTo(0, scrollY);
    return promise;
  }

  function commitEdit() {
    if (!activeEdit || activeEdit.committing) return null;
    activeEdit.committing = true;
    syncActiveEdit();
    const edit = activeEdit;
    activeEdit = null;
    flushActiveEditMarkdown(edit);

    if (edit.synced === edit.original) {
      if (edit.kind === "table") {
        rerenderPreservingScroll();
        return {rerendered: true, afterLine: edit.endLine, lineDelta: 0};
      }
      restoreEditDom(edit);
      return {rerendered: false, afterLine: edit.endLine, lineDelta: 0};
    }
    const newLineCount = countLines(edit.synced);
    const lineDelta = edit.appendMode ? 0 : newLineCount - (edit.endLine - edit.startLine);
    if (edit.kind === "table" && edit.tools) edit.tools.remove();
    if (canSurgicalPatch(edit)) {
      const env = {lineOffset: edit.startLine, editable: currentEditable, imageBase: currentImageBase};
      const html = md.render(edit.synced, env);
      const temp = document.createElement("template");
      temp.innerHTML = html;
      const frag = temp.content;
      if (edit.blockEl.tagName === "LI") {
        // Expect a single UL/OL containing the edited LI(s) when still a list item.
        if (frag.childElementCount === 1 && (frag.firstElementChild.tagName === "UL" || frag.firstElementChild.tagName === "OL")) {
          const items = Array.from(frag.firstElementChild.children);
          shiftLineAttrsAfter(edit.blockEl, edit.endLine, lineDelta);
          edit.textarea.remove();
          edit.blockEl.replaceWith(...items);
          return {rerendered: false, afterLine: edit.endLine, lineDelta};
        }
      } else if (!frag.querySelector("table,.diagram")) {
        shiftLineAttrsAfter(edit.blockEl, edit.endLine, lineDelta);
        edit.textarea.remove();
        edit.blockEl.replaceWith(frag);
        return {rerendered: false, afterLine: edit.endLine, lineDelta};
      }
    }
    rerenderPreservingScroll();
    return {rerendered: true, afterLine: edit.endLine, lineDelta};
  }

  function openInlineEdit(blockEl, appendMode = false, explicitSpec = null) {
    if (!currentEditable) return;
    if (activeEdit) commitEdit();
    flushMarkFlips();
    let startLine = 0, endLine = 0, srcStart = currentMarkdown.length, srcEnd = currentMarkdown.length;
    let srcStartBytes = 0;
    let raw = "", appendPrefix = "";
    ensureLineIndex();
    if (!appendMode) {
      const spec = explicitSpec || blockEl.dataset.src || blockEl.dataset.tableSrc;
      if (!spec) return;
      const colon = spec.indexOf(":");
      startLine = Number(spec.slice(0, colon));
      endLine = Number(spec.slice(colon + 1));
      if (!(startLine >= 0 && endLine > startLine && endLine < lineStarts.length)) return;
      srcStart = lineStarts[startLine];
      srcStartBytes = lineByteStarts[startLine];
      srcEnd = lineStarts[endLine];
      if (srcEnd > srcStart && currentMarkdown.charCodeAt(srcEnd - 1) === 10) srcEnd--;
      if (srcEnd > srcStart && currentMarkdown.charCodeAt(srcEnd - 1) === 13) srcEnd--;
      raw = currentMarkdown.slice(srcStart, srcEnd);
      if (raw.length > 65536) return;
    } else {
      srcStartBytes = lineByteStarts[lineByteStarts.length - 1];
      if (currentMarkdown.length > 0 && !currentMarkdown.endsWith("\n")) {
        appendPrefix = hasCrlf ? "\r\n" : "\n";
      }
    }

    const textarea = document.createElement("textarea");
    textarea.className = "inline-editor";
    textarea.spellcheck = false;
    textarea.setAttribute("aria-label", "Edit Markdown block");
    textarea.value = hasCrlf ? raw.replace(/\r\n/g, "\n") : raw;

    const edit = {
      blockEl, textarea, wrapper: null, hiddenNodes: null,
      startLine, endLine, srcStart, srcEnd, srcStartBytes,
      original: raw, synced: raw, appendMode, appendPrefix,
      dirtyMarkdown: false, charDelta: 0, byteDelta: 0, committing: false
    };

    if (appendMode) {
      const placeholder = output.querySelector(".inline-placeholder");
      if (placeholder) placeholder.remove();
      output.append(textarea);
    } else if (blockEl.tagName === "TR") {
      const row = document.createElement("tr");
      const cell = document.createElement("td");
      cell.colSpan = Math.max(1, blockEl.children.length);
      cell.className = "inline-row-cell";
      cell.append(textarea);
      row.append(cell);
      edit.wrapper = row;
      blockEl.hidden = true;
      blockEl.before(row);
    } else if (blockEl.tagName === "LI" && blockEl.querySelector("ul,ol")) {
      const nested = blockEl.querySelector("ul,ol");
      const hidden = [];
      for (let node = blockEl.firstChild; node && node !== nested; node = node.nextSibling) {
        if (node.nodeType === Node.ELEMENT_NODE) {
          node.hidden = true;
          hidden.push(node);
        } else {
          const marker = document.createComment("");
          node._placeholder = marker;
          node.replaceWith(marker);
          hidden.push(node);
          node = marker;
        }
      }
      edit.hiddenNodes = hidden;
      nested.before(textarea);
    } else {
      blockEl.hidden = true;
      blockEl.before(textarea);
    }

    activeEdit = edit;
    sizeTextarea(textarea);
    textarea.focus();
    textarea.setSelectionRange(textarea.value.length, textarea.value.length);

    textarea.addEventListener("input", () => {
      sizeTextarea(textarea);
      syncActiveEdit();
    });
    textarea.addEventListener("keydown", event => {
      if (event.key === "Escape" || ((event.ctrlKey || event.metaKey) && event.key === "Enter")) {
        event.preventDefault();
        commitEdit();
      }
    });
    textarea.addEventListener("blur", () => {
      // Allow a click on another block or checkbox in output to commit cleanly inside its own handler.
      queueMicrotask(() => {
        if (activeEdit === edit && document.activeElement !== textarea) commitEdit();
      });
    });
  }

  function renderDom(markdown, theme, directPan, editable, imageBase = "") {
    const version = ++revision;
    activeEdit = null;
    drag = gesture = directDrag = queued = null;
    currentMarkdown = markdown;
    currentTheme = theme;
    currentDirectPan = directPan;
    currentEditable = editable;
    currentImageBase = imageBase || "";
    hasRendered = true;
    hasCrlf = detectCrlf(markdown);
    isAscii = null;
    lineStarts = null;
    lineByteStarts = null;
    if (pendingMarkFlips) pendingMarkFlips.clear();
    output.classList.toggle("editable", editable);
    const html = md.render(markdown, {editable, imageBase: currentImageBase});
    output.innerHTML = html || (editable ? '<p class="inline-placeholder">Tap to start writing…</p>' : "");
    if (markdown.includes("|")) {
      for (const table of output.querySelectorAll("table")) breakLongTokens(table);
    }
    const boxes = markdown.includes("mermaid") || markdown.includes("MERMAID") || markdown.includes("Mermaid")
      ? Array.from(output.querySelectorAll(".diagram")) : [];
    hasDiagrams = boxes.length > 0;
    if (!boxes.length) return Promise.resolve();
    work = work.then(() => diagrams(boxes, theme, version, directPan)).catch(() => {
      if (version === revision) for (const box of boxes) fallback(box, box.textContent, "Diagram renderer unavailable");
    });
    return work;
  }

  function applyTheme(colors) {
    const dark = colors.dark !== false;
    const theme = dark
      ? {background:"#101010", surface:"#242424", text:"#e7e7e7", accent:"#ccc", muted:"#aaa", border:"#505050", code:"#d2d2d2"}
      : {background:"#fbfbfb", surface:"#eee", text:"#252525", accent:"#444", muted:"#626262", border:"#bbb", code:"#444444"};
    const style = document.documentElement.style;
    style.colorScheme = dark ? "dark" : "light";
    // The app's text size: every rem and em in the stylesheet scales from it.
    const size = colors.fontSize;
    if (typeof size === "number" && size >= 6 && size <= 72) style.fontSize = size + "px";
    else style.removeProperty("font-size");
    for (const key of Object.keys(theme)) {
      if (typeof colors[key] === "string" && /^#[a-f\d]{6}$/i.test(colors[key])) theme[key] = colors[key];
      style.setProperty("--" + key, theme[key]);
    }
    theme.dark = dark;
    return theme;
  }

  function render(markdown, colors = {}, directPan = false) {
    const theme = applyTheme(colors);
    const editable = colors.editable === undefined ? hostCanEdit() : !!colors.editable;
    const imageBase = typeof colors.imageBase === "string" ? colors.imageBase : currentImageBase;
    // Theme/font-only repaint: CSS custom properties already recolor all HTML without re-parsing.
    if (hasRendered && !hasDiagrams && !activeEdit && directPan === currentDirectPan &&
        editable === currentEditable && imageBase === currentImageBase) {
      if (markdown === null) {
        currentTheme = theme;
        return Promise.resolve();
      }
      flushMarkFlips();
      if (markdown === currentMarkdown) {
        currentTheme = theme;
        return Promise.resolve();
      }
    }
    if (markdown === null) {
      if (!hasRendered) return Promise.resolve();
      flushMarkFlips();
      if (activeEdit) { syncActiveEdit(); flushActiveEditMarkdown(activeEdit); }
      return renderDom(currentMarkdown, theme, currentDirectPan, editable, imageBase);
    }
    return renderDom(markdown, theme, directPan, editable, imageBase);
  }

  function scrollToHeading(fragment) {
    if (!fragment) { window.scrollTo(0, 0); return true; }
    try {
      const decoded = decodeURIComponent(fragment);
      let target = document.getElementById("heading-" + decoded);
      if (!target) {
        const slug = decoded.trim().toLowerCase().replace(/[^\p{L}\p{N}\s_-]/gu, "").replace(/\s+/g, "-");
        target = document.getElementById("heading-" + slug);
      }
      if (target) { target.scrollIntoView(); return true; }
    } catch { /* Malformed fragment. */ }
    return false;
  }

  // Checkbox toggle: 1-byte surgical update, O(1) line->byte lookup, zero DOM rebuild, zero scroll jump.
  // Works for both standard list checklists and checkboxes inside Markdown tables.
  output.addEventListener("change", event => {
    const box = event.target;
    if (!box?.classList?.contains("task-box")) return;
    if (!currentEditable) { box.checked = !box.checked; return; }
    const checked = box.checked;
    const isTableBox = box.dataset.taskOcc !== undefined;
    const occ = isTableBox ? Number(box.dataset.taskOcc) : -1;
    const commit = activeEdit ? commitEdit() : null;
    let lineNum = Number(box.dataset.taskLine);
    if (commit?.rerendered && lineNum >= commit.afterLine) lineNum += commit.lineDelta;
    ensureLineIndex();
    if (!(lineNum >= 0 && lineNum < lineStarts.length - 1)) return;
    const ls = lineStarts[lineNum];
    let le = lineStarts[lineNum + 1];
    if (le > ls && currentMarkdown.charCodeAt(le - 1) === 10) le--;
    if (le > ls && currentMarkdown.charCodeAt(le - 1) === 13) le--;
    const idx = isTableBox
      ? findTableTaskMarkIndex(currentMarkdown, ls, le, occ)
      : findTaskMarkIndex(currentMarkdown, ls, le);
    if (idx < 0) return;
    const nextChar = checked ? "x" : " ";
    const byteOffset = lineByteStarts[lineNum] + utf8ByteLengthRange(currentMarkdown, ls, idx);
    if (!pendingMarkFlips) pendingMarkFlips = new Map();
    pendingMarkFlips.set(idx, nextChar);
    if (commit?.rerendered) {
      const sel = isTableBox
        ? '.task-box[data-task-line="' + lineNum + '"][data-task-occ="' + occ + '"]'
        : '.task-box[data-task-line="' + lineNum + '"]';
      const live = output.querySelector(sel);
      if (live) live.checked = checked;
    }
    notifyEdit(byteOffset, 1, nextChar, false);
  });

  // Keep document navigation inside the sandboxed preview and route block/table taps to inline edit.
  output.addEventListener("click", event => {
    const control = event.target.closest?.("[data-zoom]");
    if (control) return zoomControl(control);
    const editDiagram = event.target.closest?.("[data-edit-diagram]");
    if (editDiagram) {
      const box = editDiagram.closest(".diagram");
      if (box) openInlineEdit(box, false);
      return;
    }
    if (event.target.closest?.(".task-box, .inline-editor, .table-tools, summary, .diagram-view")) return;
    const link = event.target.closest?.("a");
    if (link) {
      event.preventDefault();
      const href = link.getAttribute("href") || "";
      if (href.startsWith("#")) {
        scrollToHeading(href.slice(1));
      } else if (window.slateHost && typeof window.slateHost.openLink === "function") {
        window.slateHost.openLink(href);
      }
      return;
    }
    if (!currentEditable) return;
    const sel = window.getSelection?.();
    if (sel && !sel.isCollapsed) return;
    if (event.target.closest?.(".inline-placeholder")) {
      openInlineEdit(null, true);
      return;
    }
    const cell = event.target.closest?.("th, td");
    const tableWrap = cell?.closest?.(".table-scroll[data-table-src]");
    if (cell && tableWrap) {
      const tr = cell.parentElement;
      const colIdx = Array.prototype.indexOf.call(tr.children, cell);
      let rowIdx = -1;
      if (tr.parentElement && tr.parentElement.tagName === "TBODY") {
        rowIdx = Array.prototype.indexOf.call(tr.parentElement.children, tr);
      }
      openTableCellEdit(tableWrap, rowIdx, colIdx);
      return;
    }
    const block = event.target.closest?.("[data-src]");
    if (block) {
      openInlineEdit(block, false);
    } else if (event.target === output) {
      openInlineEdit(null, true);
    }
  });

  function insertBlock(kind) {
    if (!currentEditable) return false;
    if (activeEdit) commitEdit();
    flushMarkFlips();
    ensureLineIndex();
    const nl = hasCrlf ? "\r\n" : "\n";
    const sep = currentMarkdown.length === 0 ? "" : (currentMarkdown.endsWith("\n\n") || currentMarkdown.endsWith("\r\n\r\n") ? "" : (currentMarkdown.endsWith("\n") ? nl : nl + nl));
    if (kind === "task") {
      openInlineEdit(null, true);
      if (activeEdit && activeEdit.textarea) {
        activeEdit.textarea.value = "- [ ] ";
        sizeTextarea(activeEdit.textarea);
        syncActiveEdit();
        activeEdit.textarea.focus();
        activeEdit.textarea.setSelectionRange(6, 6);
      }
      return true;
    }
    if (kind === "table") {
      const snippet = sep + "| Column 1 | Column 2 |" + nl + "| --- | --- |" + nl + "| [ ] Task 1 |  |" + nl;
      const byteOffset = lineByteStarts[lineByteStarts.length - 1];
      currentMarkdown += snippet;
      lineStarts = null;
      lineByteStarts = null;
      notifyEdit(byteOffset, 0, snippet, false);
      renderDom(currentMarkdown, currentTheme, currentDirectPan, currentEditable, currentImageBase);
      const wraps = output.querySelectorAll(".table-scroll[data-table-src]");
      const lastWrap = wraps[wraps.length - 1];
      if (lastWrap) {
        lastWrap.scrollIntoView({block: "center"});
        openTableCellEdit(lastWrap, 0, 0);
      }
      return true;
    }
    return false;
  }

  window.slatePreview = {
    render,
    commit: commitEdit,
    scrollToHeading,
    insertBlock,
    getMarkdown: () => {
      flushMarkFlips();
      if (activeEdit) { syncActiveEdit(); flushActiveEditMarkdown(activeEdit); }
      return currentMarkdown;
    }
  };
})();
