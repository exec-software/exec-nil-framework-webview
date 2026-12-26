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
    const highlightName = 'nilwebview-spelling';
    const decoration = 'underline wavy #dc3b3b 1px';
    const wordPattern = /[\p{L}\p{M}]+(?:['’][\p{L}\p{M}]+)*/gu;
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
    const highlights = CSS.highlights;
    const highlightStyle = document.createElement('style');
    highlightStyle.textContent = `::highlight(${highlightName}) { text-decoration: ${decoration}; text-underline-offset: 0.12em; }`;

    let editor, snapshot, request, timer, watch, serial = 0;
    let decorated = false;
    let composing = false;
    const observer = new MutationObserver(() => refresh(true));
    const textarea = target => target instanceof HTMLTextAreaElement;
    const content = target => textarea(target) ? target.value : target.textContent;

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
        highlights?.get(highlightName)?.clear();
        highlights?.delete(highlightName);
        highlightStyle.remove();
    }

    function richMarks(result) {
        if (!highlights || typeof Highlight !== 'function') return;
        const marks = new Highlight();
        for (const { index, word, node } of result.parts) {
            if (!result.misses.has(word) || !editor.contains(node) || node.data.slice(index, index + word.length) !== word)
                continue;
            const range = document.createRange();
            range.setStart(node, index);
            range.setEnd(node, index + word.length);
            marks.add(range);
        }
        if (!highlightStyle.isConnected) document.documentElement.append(highlightStyle);
        highlights.set(highlightName, marks);
    }

    function paint(result) {
        if (!result.misses.size) return;
        if (!textarea(editor)) {
            richMarks(result);
            return;
        }
        const fragment = document.createDocumentFragment();
        let cursor = 0;
        for (const { index, word } of result.parts) {
            if (!result.misses.has(word)) continue;
            fragment.append(result.text.slice(cursor, index));
            const mark = document.createElement('span');
            mark.style.textDecoration = decoration;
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

    function collect(text, node = null) {
        return [...text.matchAll(wordPattern)].filter(part => part[0].length <= 64)
            .map(part => ({ index: part.index, word: part[0], node }));
    }

    function collectRich() {
        const parts = [];
        const walker = document.createTreeWalker(editor, NodeFilter.SHOW_TEXT);
        for (let node; (node = walker.nextNode()); ) {
            if (node.parentElement.isContentEditable && node.parentElement.spellcheck)
                parts.push(...collect(node.data, node));
        }
        return parts;
    }

    function update() {
        if (composing || !isEditor(editor) || document.activeElement !== editor || content(editor) !== snapshot || !snapshot ||
            snapshot.length > textLimit) return;
        const parts = textarea(editor) ? collect(snapshot) : collectRich();
        const words = [...new Set(parts.map(part => part.word))];
        if (!words.length) return;
        request = { text: snapshot, parts, words, offset: 0, misses: new Set() };
        sendNext(request);
    }

    function refresh(force = false) {
        const current = document.activeElement;
        if (!isEditor(current)) {
            if (editor) clear();
            editor = snapshot = undefined;
            composing = false;
            observer.disconnect();
            clearInterval(watch);
            watch = undefined;
            return;
        }
        if (!watch) watch = setInterval(() => refresh(), 250);
        if (current !== editor) {
            composing = false;
            observer.disconnect();
            if (!textarea(current)) observer.observe(current, { subtree: true, characterData: true, childList: true,
                attributes: true, attributeFilter: ['contenteditable', 'spellcheck'] });
        }
        if (force || current !== editor || content(current) !== snapshot || (request && performance.now() - request.sent > 1800)) {
            clear();
            editor = current;
            snapshot = content(current);
            if (!composing) timer = setTimeout(update, 180);
        } else {
            layout();
        }
    }

    globalThis.nilwebviewReceiveSpellingMarks = (id, indexes) => {
        const result = request;
        if (!result || result.sequence !== id || !isEditor(editor) || document.activeElement !== editor ||
            content(editor) !== result.text) return;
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
    addEventListener('compositionstart', event => {
        if (event.target === editor) {
            composing = true;
            clear();
        }
    }, true);
    addEventListener('compositionend', event => {
        if (event.target === editor) {
            composing = false;
            refresh(true);
        }
    }, true);
    addEventListener('focusin', () => refresh(), true);
    addEventListener('focusout', () => queueMicrotask(() => refresh()), true);
    addEventListener('scroll', layout, true);
    addEventListener('resize', layout);
    addEventListener('load', () => refresh(true), { once: true });
};
)JS";
} // namespace nilwebview
