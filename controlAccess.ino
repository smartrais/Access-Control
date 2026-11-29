#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <LiquidCrystal_I2C.h>
#include <Keypad.h>
#include <Servo.h>
#include <EEPROM.h>
#include <avr/pgmspace.h>

// Arduino Uno R3 (ATmega328P). Wire uses A4/A5 and SPI uses D11–D13.
// RC522 RST is wired to 3.3 V. UINT8_MAX disables GPIO-controlled reset.
constexpr byte RFID_CS = 10, RFID_RST = UINT8_MAX;
constexpr byte BUZZER = A0, SERVO_PIN = A1, GREEN_LED = A2, RED_LED = A3;
constexpr int LOCK_ANGLE = 0, OPEN_ANGLE = 90;
constexpr uint32_t OPEN_MS = 4000, PROMPT_MS = 10000, MENU_IDLE_MS = 60000;
constexpr bool REQUIRE_SETTINGS_PIN = true;
constexpr bool ENABLE_RFID = true;
constexpr uint8_t MAX_CARDS = 32;
constexpr size_t CARD_SIZE = 11; // UID length followed by up to ten UID bytes.
constexpr int EEPROM_MAGIC = 0, EEPROM_PIN = 4, EEPROM_COUNT = 9;
constexpr int EEPROM_CARDS = 10;
constexpr uint32_t STORAGE_FORMAT = 0x554E4F31UL;

char keys[4][4] = {
  {'1', '2', '3', 'A'}, {'4', '5', '6', 'B'},
  {'7', '8', '9', 'C'}, {'*', '0', '#', 'D'}
};
byte rows[] = {2, 3, 4, 5};
byte cols[] = {6, 7, 8, 9};
Keypad keypad(makeKeymap(keys), rows, cols, 4, 4);
constexpr byte LCD_ADDRESS = 0x27;
LiquidCrystal_I2C lcd(LCD_ADDRESS, 16, 2);
bool lcdReady = false;
bool rfidReady = false;
bool rfidStartupPending = ENABLE_RFID;
bool eepromInitialized = false;
MFRC522 reader(RFID_CS, RFID_RST);
Servo lockServo;

enum class State {
  Idle, SettingsAuth, Menu, PinIntro, NewPin, SavePin,
  ScanCard, SaveCard, Granted, Denied, Notice, Fault
};
State state = State::Idle;
State noticeReturn = State::Idle;
uint32_t stateSince = 0, lastActivity = 0;
bool cardCancelShown = false;
char accessPin[5] = "1234";
char pendingPin[5] = {};
uint8_t pendingCard[CARD_SIZE] = {};
uint8_t cardCount = 0;

char digits[5] = {};
uint8_t digitCount = 0;
bool starred = false, overflow = false;

// Explicit declarations keep the Arduino sketch preprocessor from generating
// prototypes ahead of the State declaration.
void show(const __FlashStringHelper *top, const __FlashStringHelper *bottom = nullptr);
void enter(State next);
void initializeStorageForSave();
void notice(const __FlashStringHelper *message, State next);

void show(const __FlashStringHelper *top, const __FlashStringHelper *bottom) {
  // Use the same RAM-string print overload as the LCD-only test.
  if (!lcdReady) return;
  char line[17] = {};
  lcd.clear();
  lcd.setCursor(0, 0);
  strncpy_P(line, reinterpret_cast<PGM_P>(top), 16);
  lcd.print(line);
  if (bottom) {
    lcd.setCursor(0, 1);
    strncpy_P(line, reinterpret_cast<PGM_P>(bottom), 16);
    lcd.print(line);
  }
}

void clearEntry() {
  digitCount = 0;
  digits[0] = '\0';
  starred = false;
  overflow = false;
}

void enter(State next) {
  state = next;
  stateSince = lastActivity = millis();
  clearEntry();
  switch (next) {
    case State::Idle: show(F("Welcome"), F("Enter PIN or tag")); break;
    case State::SettingsAuth: show(F("Welcome menu"), F("Enter PIN#")); break;
    case State::Menu: show(F("Welcome"), F("*0011# / *1100#")); break;
    case State::PinIntro: show(F("Change password"), F("Please wait")); break;
    case State::NewPin: show(F("Change password"), F("*new psd#")); break;
    case State::SavePin: show(F("A = Save"), F("B = Cancel")); break;
    case State::ScanCard:
      show(F("Add card"), rfidReady ? F("Scan new card") : F("Reader offline"));
      break;
    case State::SaveCard:
      cardCancelShown = false;
      show(F("Card detected"), F("Confirm = A"));
      break;
    case State::Granted:
      show(F("Access OK"));
      lockServo.write(OPEN_ANGLE);
      digitalWrite(GREEN_LED, HIGH);
      break;
    case State::Denied: show(F("No access")); break;
    case State::Fault: show(F("System fault"), F("Check hardware")); break;
    case State::Notice: break;
  }
}

void notice(const __FlashStringHelper *message, State next) {
  noticeReturn = next;
  enter(State::Notice);
  show(message);
}

int cardAddress(uint8_t index) {
  return EEPROM_CARDS + index * CARD_SIZE;
}

bool isKnownCard(const uint8_t *card) {
  uint8_t storedCard[CARD_SIZE];
  for (uint8_t i = 0; i < cardCount; ++i) {
    EEPROM.get(cardAddress(i), storedCard);
    if (memcmp(storedCard, card, CARD_SIZE) == 0) return true;
  }
  return false;
}

void receiveCard() {
  if (!reader.PICC_IsNewCardPresent() || !reader.PICC_ReadCardSerial()) return;
  uint8_t card[CARD_SIZE] = {};
  const byte size = reader.uid.size;
  if (size == 4 || size == 7 || size == 10) {
    card[0] = size;
    memcpy(card + 1, reader.uid.uidByte, size);
  }
  reader.PICC_HaltA();
  reader.PCD_StopCrypto1();

  if (state == State::Idle) {
    enter(card[0] && isKnownCard(card) ? State::Granted : State::Denied);
  } else if (state == State::ScanCard) {
    if (!card[0]) {
      notice(F("Unsupported card"), State::ScanCard);
    } else if (isKnownCard(card)) {
      notice(F("Already added"), State::ScanCard);
    } else if (cardCount >= MAX_CARDS) {
      notice(F("Card list full"), State::Menu);
    } else {
      memcpy(pendingCard, card, CARD_SIZE);
      enter(State::SaveCard);
    }
  }
}

void submitEntry() {
  const bool valid = digitCount == 4 && !overflow;
  const bool matchesPin = valid && !starred && strcmp(digits, accessPin) == 0;

  switch (state) {
    case State::Idle:
      if (valid && starred && strcmp(digits, "0000") == 0) {
        enter(REQUIRE_SETTINGS_PIN ? State::SettingsAuth : State::Menu);
        if (!REQUIRE_SETTINGS_PIN) show(F("Welcome menu"), F("*0011# / *1100#"));
      } else {
        enter(matchesPin ? State::Granted : State::Denied);
      }
      break;
    case State::SettingsAuth:
      enter(matchesPin ? State::Menu : State::Denied);
      if (matchesPin) show(F("Welcome menu"), F("*0011# / *1100#"));
      break;
    case State::Menu:
      if (valid && starred && strcmp(digits, "0011") == 0) {
        enter(State::PinIntro);
      } else if (valid && starred && strcmp(digits, "1100") == 0) {
        enter(State::ScanCard);
      } else {
        notice(F("Unknown command"), State::Menu);
      }
      break;
    case State::NewPin:
      if (valid && starred) {
        memcpy(pendingPin, digits, sizeof(pendingPin));
        enter(State::SavePin);
      } else {
        notice(F("Use *4 digits#"), State::NewPin);
      }
      break;
    default: break;
  }
}

void handleKey(char key) {
  if (!key || state == State::Fault || state == State::Notice ||
      state == State::Granted || state == State::Denied) return;

  lastActivity = millis();
  if (key == 'B') {
    if (state == State::Menu || state == State::SettingsAuth || state == State::Idle) {
      enter(State::Idle);
    } else {
      enter(State::Menu);
    }
    return;
  }

  if (state == State::SavePin || state == State::SaveCard) {
    if (key != 'A') return;
    initializeStorageForSave();
    if (state == State::SavePin) {
      EEPROM.put(EEPROM_PIN, pendingPin); // Four digits plus the terminator.
      memcpy(accessPin, pendingPin, sizeof(accessPin));
      notice(F("Password saved"), State::Menu);
    } else {
      EEPROM.put(cardAddress(cardCount), pendingCard);
      // Publish the count only after writing the complete record.
      EEPROM.update(EEPROM_COUNT, ++cardCount);
      notice(F("Card saved"), State::Menu);
    }
    return;
  }

  if (state == State::PinIntro || state == State::ScanCard) return;
  if (key == '*') {
    clearEntry();
    starred = true;
  } else if (key == '#') {
    submitEntry();
  } else if (key >= '0' && key <= '9') {
    if (digitCount < 4) {
      digits[digitCount++] = key;
      digits[digitCount] = '\0';
    } else {
      overflow = true;
    }
  }
}

void updateState(uint32_t now) {
  const uint32_t elapsed = now - stateSince;
  switch (state) {
    case State::Granted:
      if (elapsed >= OPEN_MS) {
        lockServo.write(LOCK_ANGLE);
        digitalWrite(GREEN_LED, LOW);
        enter(State::Idle);
      }
      break;
    case State::Denied: {
      // Three 150 ms beeps and red flashes, separated by 150 ms pauses.
      const bool pulse = elapsed < 900 && elapsed % 300 < 150;
      digitalWrite(RED_LED, pulse);
      digitalWrite(BUZZER, pulse);
      if (elapsed >= 1800) enter(State::Idle);
      break;
    }
    case State::PinIntro:
      if (elapsed >= PROMPT_MS) enter(State::NewPin);
      break;
    case State::SaveCard:
      if (elapsed >= PROMPT_MS && !cardCancelShown) {
        cardCancelShown = true;
        show(F("Confirm = A"), F("Cancel = B"));
      }
      break;
    case State::Notice:
      if (elapsed >= 1500) enter(noticeReturn);
      break;
    default: break;
  }

  if (state == State::Idle && millis() - lastActivity >= 15000) clearEntry();
  if (state != State::Idle && state != State::Fault &&
      millis() - lastActivity >= MENU_IDLE_MS) enter(State::Idle);
}

void initializeStorageForSave() {
  if (eepromInitialized) return;
  EEPROM.put(EEPROM_PIN, accessPin);
  EEPROM.update(EEPROM_COUNT, cardCount);
  EEPROM.put(EEPROM_MAGIC, STORAGE_FORMAT);
  eepromInitialized = true;
}

bool loadSettings() {
  if (EEPROM_CARDS + MAX_CARDS * CARD_SIZE > static_cast<size_t>(EEPROM.length())) return false;
  uint32_t format = 0;
  EEPROM.get(EEPROM_MAGIC, format);
  eepromInitialized = format == STORAGE_FORMAT;
  if (!eepromInitialized) {
    memcpy(accessPin, "1234", sizeof(accessPin));
    cardCount = 0;
    return true;
  }

  EEPROM.get(EEPROM_PIN, accessPin);
  if (accessPin[4] != '\0') return false;
  for (byte i = 0; i < 4; ++i) {
    if (accessPin[i] < '0' || accessPin[i] > '9') return false;
  }
  cardCount = EEPROM.read(EEPROM_COUNT);
  return cardCount <= MAX_CARDS;
}

bool startReader() {
  using RC = MFRC522;
  pinMode(RFID_CS, OUTPUT);
  digitalWrite(RFID_CS, HIGH);
  SPI.begin();

  const byte version = reader.PCD_ReadRegister(RC::VersionReg);
  if (version == 0 || version == 0xFF) {
    Serial.println(F("RC522 offline; keypad still works"));
    return false;
  }

  reader.PCD_WriteRegister(RC::CommandReg, RC::PCD_SoftReset);
  const uint32_t resetStarted = millis();
  delay(50);
  while (reader.PCD_ReadRegister(RC::CommandReg) & 0x10) {
    if (millis() - resetStarted >= 150) {
      Serial.println(F("RC522 reset timed out; keypad still works"));
      return false;
    }
    delay(1);
  }

  reader.PCD_WriteRegister(RC::TxModeReg, 0x00);
  reader.PCD_WriteRegister(RC::RxModeReg, 0x00);
  reader.PCD_WriteRegister(RC::ModWidthReg, 0x26);
  // Start a 25 ms receive timeout automatically after transmission.
  reader.PCD_WriteRegister(RC::TModeReg, 0x80);
  reader.PCD_WriteRegister(RC::TPrescalerReg, 0xA9);
  reader.PCD_WriteRegister(RC::TReloadRegH, 0x03);
  reader.PCD_WriteRegister(RC::TReloadRegL, 0xE8);
  reader.PCD_WriteRegister(RC::TxASKReg, 0x40);
  reader.PCD_WriteRegister(RC::ModeReg, 0x3D);
  reader.PCD_AntennaOn();
  Serial.print(F("RC522 version: 0x"));
  Serial.println(version, HEX);
  return true;
}

void setup() {
  Serial.begin(9600);
  Serial.println(F("Uno access control V3"));

  pinMode(GREEN_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER, OUTPUT);
  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, LOW);
  digitalWrite(BUZZER, LOW);

  Serial.println(F("LED test: green A2, then red A3"));
  digitalWrite(GREEN_LED, HIGH);
  delay(500);
  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, HIGH);
  delay(500);
  digitalWrite(RED_LED, LOW);

  Serial.println(F("Checking LCD at 0x27"));
  Wire.begin();
#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(25000, true);
#endif
  Wire.beginTransmission(LCD_ADDRESS);
  lcdReady = Wire.endTransmission() == 0;
  if (lcdReady) {
    lcd.init();
    lcd.backlight();
    show(F("Starting..."), F("Arduino Uno"));
    Serial.println(F("LCD acknowledged"));
  } else {
    Serial.println(F("LCD missing at 0x27; check A4/A5 and power"));
  }

  show(F("Starting..."), F("Checking EEPROM"));
  Serial.println(F("Checking EEPROM"));
  if (!loadSettings()) {
    Serial.println(F("EEPROM settings invalid"));
    enter(State::Fault);
    return;
  }

  Serial.println(F("Initializing servo on A1"));
  lockServo.attach(SERVO_PIN, 1000, 2000);
  if (!lockServo.attached()) {
    Serial.println(F("Servo signal initialization failed"));
    enter(State::Fault);
    return;
  }
  lockServo.write(LOCK_ANGLE);

  enter(State::Idle);
  Serial.println(F("READY: enter a four-digit PIN followed by #"));
}

void loop() {
  if (rfidStartupPending && state == State::Idle && millis() - stateSince >= 500) {
    rfidStartupPending = false;
    Serial.println(F("Checking RC522 over SPI"));
    rfidReady = startReader();
  }
  updateState(millis());
  handleKey(keypad.getKey());
  if (rfidReady && (state == State::Idle || state == State::ScanCard)) {
    receiveCard();
  }
}
