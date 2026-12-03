/* Native clipboard write extension for the checked WebView provider ABI.
 * Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT */
#ifndef NILWEBVIEW_CLIPBOARD_V1_H
#define NILWEBVIEW_CLIPBOARD_V1_H
#ifndef NILWEBVIEW_PROVIDER_V1_H
#error "Include the provider ABI before the clipboard extension"
#endif

#define NILWV_CLIPBOARD_V1_SYMBOL "nilwebview_provider_v1_clipboard"
#define NILWV_CLIPBOARD_MAX_TEXT_BYTES UINT64_C(65536)

enum nilwv_clipboard_command_v1 {
    NILWV_CLIPBOARD_SUPPORTED = 1,
    NILWV_CLIPBOARD_SET_TEXT = 2
};

/* SUPPORTED takes empty text and returns a Boolean in result.number.
 * SET_TEXT requires a live mapped owner window and bounded UTF-8 without
 * embedded NUL. It returns 1 if the native clipboard accepted the text.
 * Empty text is valid. The provider neither reads clipboard data nor sends
 * the supplied text to browser content or returns it in an event. */
typedef void (NILWV_CALL *nilwv_clipboard_v1_fn)(
    nilwv_context_v1 *, int64_t, int64_t, nilwv_text_v1, nilwv_result_v1 *);
#endif
