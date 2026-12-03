/* Isolated loopback browser surfaces for an owned WebView window.
 * Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT */
#ifndef NILWEBVIEW_PREVIEW_V1_H
#define NILWEBVIEW_PREVIEW_V1_H
#ifndef NILWEBVIEW_PROVIDER_V1_H
#error "Include the provider ABI before the preview extension"
#endif

#define NILWV_PREVIEW_V1_SYMBOL "nilwebview_provider_v1_preview"

enum nilwv_preview_command_v1 {
    NILWV_PREVIEW_OPEN = 1,
    NILWV_PREVIEW_BOUNDS = 2,
    NILWV_PREVIEW_BACK = 3,
    NILWV_PREVIEW_FORWARD = 4,
    NILWV_PREVIEW_RELOAD = 5,
    NILWV_PREVIEW_CLOSE = 6,
    NILWV_PREVIEW_STATE = 7
};

/* OPEN accepts an HTTP IPv4 loopback URL with an explicit port, distinct
 * from the owning page. BOUNDS accepts a JSON array of four logical-pixel
 * integers, or empty text to hide. STATE returns a JSON object. Other
 * successful results carry empty text. The view does not share its session,
 * JavaScript channels, or native callbacks with the owning page. */
typedef void (NILWV_CALL *nilwv_preview_v1_fn)(
    nilwv_context_v1 *, int64_t, int64_t, nilwv_text_v1, nilwv_result_v1 *);

#endif
