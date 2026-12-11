// Minimal Telegram Bot API client. Network task only.
//
// Replaces UniversalTelegramBot, which read a fixed number of bytes per response and
// stopped at the first pause: a reply longer than its buffer (a button press carries
// the whole panel message) was cut short, the rest stayed in the kept-alive
// connection, and every later reply was misread. Here each response is read to its
// end, parsed through a filter (any size fits in a small buffer), and the connection
// is dropped after any error so the next request starts clean.
#pragma once
#include <Arduino.h>

namespace telegram {

struct Update {
  long id = 0;
  bool button = false;  // an inline keyboard press
  bool tooLong = false;  // couldn't be read: skip it
  String chatId;
  int messageId = 0;  // for a button: the message holding the keyboard
  String text;        // message text, or the button's callback data
  String from;        // sender's first name
  String queryId;     // for a button: answered with answer()
};

void setToken(const String& token);
bool getMe();

// The first update after `lastId`; asking also confirms everything up to `lastId`.
// Returns 1 with `out` filled, 0 when there is none, -1 on a network error.
int next(long lastId, Update& out);

// `keyboard`: inline keyboard rows as JSON, or empty. `messageId` != 0 edits that message.
bool send(const String& chatId, const String& text, const String& keyboard = "",
          int messageId = 0);
bool answer(const String& queryId, const String& text);

// Closes the TLS session, e.g. to free memory for a firmware download.
void stop();

// The last failure, for /status ("HTTP -1 connection refused"); empty if none yet.
String lastError();

}  // namespace telegram
