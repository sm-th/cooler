// Step 1: capture the AC remote. Point the remote at the IR receiver,
// press buttons, read the protocol and state from the serial monitor.
#include <Arduino.h>
#include <IRrecv.h>
#include <IRac.h>
#include <IRutils.h>

constexpr uint16_t kRecvPin = 14;       // IR receiver OUT
constexpr uint16_t kCaptureBufferSize = 1024;  // AC frames are long
constexpr uint8_t kAcFrameGapMs = 50;  // AC protocols need a longer gap than TV remotes (lib default 15)

IRrecv irrecv(kRecvPin, kCaptureBufferSize, kAcFrameGapMs, true);
decode_results results;

void setup() {
  Serial.begin(115200);
  irrecv.setUnknownThreshold(12);
  irrecv.enableIRIn();
  Serial.printf("\nIR capture ready on GPIO %u\n", kRecvPin);
}

void loop() {
  if (!irrecv.decode(&results)) return;

  Serial.println(resultToHumanReadableBasic(&results));
  if (IRac::isProtocolSupported(results.decode_type)) {
    Serial.println("AC protocol supported by IRac: yes");
    Serial.println(IRAcUtils::resultAcToString(&results));
  } else {
    Serial.println("AC protocol supported by IRac: no, raw capture below");
    Serial.println(resultToSourceCode(&results));
  }
  Serial.println("----");
  yield();
}
