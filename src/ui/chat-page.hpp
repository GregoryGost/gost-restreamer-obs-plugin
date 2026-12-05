#pragma once

#include "ui/text-lookup.hpp"

class QWidget;

namespace gost {

class ChatController;

// Создаёт страницу с прокруткой. controller переживает страницу и хранит применённые настройки и ленту.
QWidget *createChatPage(ChatController &controller, const TextLookup &text, QWidget *parent);

} // namespace gost
