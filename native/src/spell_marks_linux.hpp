// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once

namespace nilwebview {
// GTK WebKit exposes continuous spelling as a process-wide preference. Keep
// the marks local to the opt-in editor in the trusted window and leave its
// native text, selection, editing history and input handling intact.
inline constexpr char spelling_marks_script[] = R"JS(
const createSpellingMarks = (isEditor, send) => {
    const batchSize = 256;
    const textLimit = 65536;
    const layoutProperties = [
        'direction', 'fontFamily', 'fontFeatureSettings', 'fontKerning', 'fontOpticalSizing',
        'fontSize', 'fontStretch', 'fontStyle', 'fontVariant', 'fontWeight',
        'fontVariationSettings', 'letterSpacing', 'lineHeight', 'overflowWrap', 'paddingBottom',
        'paddingLeft', 'paddingRight', 'paddingTop', 'tabSize', 'textAlign',
        'textIndent', 'textTransform', 'whiteSpace', 'wordBreak', 'wordSpacing', 'writingMode',
    ];
    const host = document.createElement('div');
    host.setAttribute('aria-hidden', 'true');
    host.inert = true;
    host.style.cssText = 'all:initial;position:fixed;display:none;pointer-events:none;z-index:2147483647';
    const shadow = host.attachShadow({ mode: 'closed' });
    const mirror = document.createElement('div');
    mirror.style.cssText = 'all:initial;box-sizing:border-box;display:block;overflow:hidden;width:100%;height:100%;color:transparent;text-shadow:none';
    shadow.append(mirror);

    let editor, snapshot, request, timer, watch, serial = 0;
    let decorated = false;

    function layout() {
        if (!decorated || !isEditor(editor) || !editor.isConnected || document.activeElement !== editor) {
            host.style.display = 'none';
            return;
        }
        const rect = editor.getBoundingClientRect();
        if (!rect.width || !rect.height) {
            host.style.display = 'none';
            return;
        }
        const style = getComputedStyle(editor);
        if (style.visibility !== 'visible') {
            host.style.display = 'none';
            return;
        }
        for (const name of layoutProperties) mirror.style[name] = style[name];
        host.style.left = `${rect.left + editor.clientLeft}px`;
        host.style.top = `${rect.top + editor.clientTop}px`;
        host.style.width = `${editor.clientWidth}px`;
        host.style.height = `${editor.clientHeight}px`;
        host.style.display = 'block';
        mirror.scrollTop = editor.scrollTop;
        mirror.scrollLeft = editor.scrollLeft;
    }

    function clear() {
        clearTimeout(timer);
        request = undefined;
        decorated = false;
        host.style.display = 'none';
        mirror.replaceChildren();
    }

    function paint(result) {
        if (!result.misses.size) return;
        const fragment = document.createDocumentFragment();
        let cursor = 0;
        for (const { index, 0: word } of result.parts) {
            if (!result.misses.has(word)) continue;
            fragment.append(result.text.slice(cursor, index));
            const mark = document.createElement('span');
            mark.style.textDecoration = 'underline wavy #dc3b3b 1px';
            mark.style.textUnderlineOffset = '0.12em';
            mark.textContent = word;
            fragment.append(mark);
            cursor = index + word.length;
        }
        fragment.append(result.text.slice(cursor));
        if (result.text.endsWith('\n')) fragment.append('\u200b');
        mirror.replaceChildren(fragment);
        if (!host.isConnected) document.documentElement.append(host);
        decorated = true;
        layout();
    }

    function sendNext(result) {
        result.batch = result.words.slice(result.offset, result.offset + batchSize);
        result.offset += result.batch.length;
        result.sequence = ++serial;
        result.sent = performance.now();
        send.postMessage(['marks', result.sequence, result.batch]);
    }

    function update() {
        if (!isEditor(editor) || document.activeElement !== editor || editor.value !== snapshot || !snapshot ||
            snapshot.length > textLimit) return;
        const parts = [...snapshot.matchAll(/[\p{L}\p{M}]+(?:['’][\p{L}\p{M}]+)*/gu)]
            .filter(part => part[0].length <= 64);
        const words = [...new Set(parts.map(part => part[0]))];
        if (!words.length) return;
        request = { text: snapshot, parts, words, offset: 0, misses: new Set() };
        sendNext(request);
    }

    function refresh(force = false) {
        const current = document.activeElement;
        if (!isEditor(current)) {
            if (editor) clear();
            editor = snapshot = undefined;
            clearInterval(watch);
            watch = undefined;
            return;
        }
        if (!watch) watch = setInterval(() => refresh(), 250);
        if (force || current !== editor || current.value !== snapshot || (request && performance.now() - request.sent > 1800)) {
            clear();
            editor = current;
            snapshot = current.value;
            timer = setTimeout(update, 180);
        } else {
            layout();
        }
    }

    globalThis.nilwebviewReceiveSpellingMarks = (id, indexes) => {
        const result = request;
        if (!result || result.sequence !== id || !isEditor(editor) || document.activeElement !== editor ||
            editor.value !== result.text) return;
        for (const index of indexes) result.misses.add(result.batch[index]);
        if (result.offset < result.words.length) {
            sendNext(result);
        } else {
            request = undefined;
            paint(result);
        }
    };
    globalThis.nilwebviewRefreshSpellingMarks = () => refresh(true);
    addEventListener('input', event => { if (event.target === editor) refresh(); }, true);
    addEventListener('focusin', () => refresh(), true);
    addEventListener('focusout', () => queueMicrotask(() => refresh()), true);
    addEventListener('scroll', layout, true);
    addEventListener('resize', layout);
    addEventListener('load', () => refresh(true), { once: true });
};
)JS";
} // namespace nilwebview
