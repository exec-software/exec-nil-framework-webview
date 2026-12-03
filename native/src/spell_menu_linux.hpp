// Copyright (C) 2026 Execute Software. SPDX-License-Identifier: MIT
#pragma once
#include <webkit/webkit.h>
#include <memory>
#include <string>

namespace nilwebview {

class SpellMenu {
public:
    SpellMenu(WebKitWebView *view, WebKitUserContentManager *manager, std::string uri);
    ~SpellMenu();
    bool install();
    bool replace_words(const std::string &words);
    std::string take_learned_word();
    void document_changed() noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
    WebKitUserContentManager *manager_;
    gulong menu_handler_ = 0;
    gulong message_handler_ = 0;
    bool registered_ = false;
};
} // namespace nilwebview
