#include "telegram.h"

#include <ArduinoJson.h>
#include <NetworkClientSecure.h>

namespace telegram {
namespace {

constexpr const char* kHost = "api.telegram.org";
constexpr uint32_t kTimeoutMs = 10000;

NetworkClientSecure client;
String token;
bool configured = false;
String lastErrorText;

enum class Result { Ok, TooBig, Failed };

void drop() { client.stop(); }

Result fail(const String& why) {
  lastErrorText = why;
  drop();
  return Result::Failed;
}

// Waits for the next byte of the reply; -1 on timeout. Only available() is polled:
// connected() reads from the TLS session itself and can tear it down mid-reply.
int readByte(uint32_t deadline) {
  while (!client.available()) {
    if ((int32_t)(millis() - deadline) >= 0) return -1;
    delay(1);
  }
  return client.read();
}

// The reply body as a stream for ArduinoJson: exactly Content-Length bytes.
struct Body {
  size_t left;
  uint32_t deadline;
  int read() {
    if (!left) return -1;
    int c = readByte(deadline);
    if (c >= 0) --left;
    return c;
  }
  size_t readBytes(char* buffer, size_t length) {
    size_t n = 0;
    for (int c; n < length && (c = read()) >= 0;) buffer[n++] = (char)c;
    return n;
  }
};

// POSTs `body` (JSON) to the Bot API `method` over one kept-alive TLS session and
// parses the reply through `filter`. The reply is always read to its last byte, so
// the session stays in step; after any failure it is closed and reopened next time.
Result request(const char* method, const String& body, JsonDocument& doc,
               const JsonDocument& filter) {
  if (!token.length()) return Result::Failed;
  if (!configured) {
    client.useBuiltinCACertBundle();
    configured = true;
  }
  if (!client.connected()) {
    client.stop();
    if (!client.connect(kHost, 443, kTimeoutMs)) return fail("connect failed");
  }
  client.print(String("POST /bot") + token + "/" + method + " HTTP/1.1\r\nHost: " + kHost +
               "\r\nContent-Type: application/json\r\nContent-Length: " + body.length() +
               "\r\nConnection: keep-alive\r\n\r\n");
  client.print(body);

  uint32_t sentAt = millis(), deadline = sentAt + kTimeoutMs;
  size_t received = 0;
  String line;
  int status = 0;
  long length = -1;
  for (bool first = true;; first = false) {  // status line, then headers up to a blank line
    line = "";
    for (int c; (c = readByte(deadline)) != '\n';) {
      if (c < 0) {
        return fail("no reply after " + String(received) + " bytes, " +
                    String(millis() - sentAt) + " ms, connected " + String(client.connected()));
      }
      ++received;
      if (c != '\r') line += (char)c;
    }
    if (first) {
      status = line.substring(line.indexOf(' ') + 1).toInt();
    } else if (!line.length()) {
      break;
    } else {
      line.toLowerCase();
      if (line.startsWith("content-length:")) length = line.substring(15).toInt();
    }
  }
  if (length < 0) return fail("HTTP " + String(status) + " without Content-Length");

  Body reader{(size_t)length, deadline};
  DeserializationError error = deserializeJson(doc, reader, DeserializationOption::Filter(filter));
  while (reader.left) {  // whatever the parser didn't need, e.g. after NoMemory
    if (reader.read() < 0) return fail("reply cut short");
  }
  if (error == DeserializationError::NoMemory) {
    lastErrorText = "reply too big";
    return Result::TooBig;
  }
  if (error) return fail("HTTP " + String(status) + ", JSON " + error.c_str());
  if (status == 200 && doc["ok"] == true) return Result::Ok;
  lastErrorText = "HTTP " + String(status);
  return Result::Failed;
}

Result requestOk(const char* method, const String& body) {
  StaticJsonDocument<32> filter;
  filter["ok"] = true;
  StaticJsonDocument<64> doc;
  return request(method, body, doc, filter);
}

}  // namespace

void setToken(const String& value) {
  if (value == token) return;
  token = value;
  drop();
}

bool getMe() { return requestOk("getMe", "{}") == Result::Ok; }

int next(long lastId, Update& out) {
  String body = "{\"offset\":" + String(lastId + 1) + ",\"limit\":1,\"timeout\":0}";
  StaticJsonDocument<512> filter;
  filter["ok"] = true;
  JsonObject f = filter["result"].createNestedObject();
  f["update_id"] = true;
  f["message"]["text"] = true;
  f["message"]["chat"]["id"] = true;
  f["message"]["from"]["first_name"] = true;
  JsonObject fq = f.createNestedObject("callback_query");
  fq["id"] = true;
  fq["data"] = true;
  fq["from"]["first_name"] = true;
  fq["message"]["chat"]["id"] = true;
  fq["message"]["message_id"] = true;

  DynamicJsonDocument doc(3072);
  Result result = request("getUpdates", body, doc, filter);
  if (result == Result::TooBig) {
    // A huge message: read just its id so the caller can skip it.
    StaticJsonDocument<64> idFilter;
    idFilter["ok"] = true;
    idFilter["result"][0]["update_id"] = true;
    StaticJsonDocument<128> ids;
    if (request("getUpdates", body, ids, idFilter) != Result::Ok || !ids["result"].size()) return -1;
    out = Update();
    out.id = ids["result"][0]["update_id"];
    out.tooLong = true;
    return 1;
  }
  if (result != Result::Ok) return -1;
  JsonArray updates = doc["result"];
  if (updates.isNull() || !updates.size()) return 0;

  JsonObject u = updates[0];
  out = Update();
  out.id = u["update_id"];
  JsonObject query = u["callback_query"];
  JsonObject message = u["message"];
  if (!query.isNull()) {
    out.button = true;
    out.queryId = query["id"].as<String>();
    out.text = query["data"] | "";
    out.from = query["from"]["first_name"] | "";
    out.chatId = query["message"]["chat"]["id"].as<String>();
    out.messageId = query["message"]["message_id"] | 0;
  } else if (!message.isNull()) {
    out.text = message["text"] | "";
    out.from = message["from"]["first_name"] | "";
    out.chatId = message["chat"]["id"].as<String>();
  }  // other kinds of update keep only their id
  return 1;
}

bool send(const String& chatId, const String& text, const String& keyboard, int messageId) {
  DynamicJsonDocument body(chatId.length() + text.length() + keyboard.length() + 256);
  body["chat_id"] = chatId;
  if (messageId) body["message_id"] = messageId;
  body["text"] = text;
  if (keyboard.length()) body["reply_markup"]["inline_keyboard"] = serialized(keyboard);
  String json;
  serializeJson(body, json);
  return requestOk(messageId ? "editMessageText" : "sendMessage", json) == Result::Ok;
}

bool answer(const String& queryId, const String& text) {
  StaticJsonDocument<256> body;
  body["callback_query_id"] = queryId;
  body["text"] = text;
  String json;
  serializeJson(body, json);
  return requestOk("answerCallbackQuery", json) == Result::Ok;
}

void stop() { drop(); }

String lastError() { return lastErrorText; }

}  // namespace telegram
