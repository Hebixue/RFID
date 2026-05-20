#include <SPI.h>
#include <MFRC522.h>
#include <U8glib.h>

#define SS_PIN    53
#define RST_PIN   48
MFRC522 rfid(SS_PIN, RST_PIN);
U8GLIB_SSD1306_128X64 u8g(U8G_I2C_OPT_NONE);

// 系统参数
String currentUID = "";
byte balance = 0;                  // 卡片只存 1 字节，受 MIFARE 块格式限制
byte fare = 1;                     // balance 限 255，fare 也无需超过
const byte dataBlock = 1;
bool isBalanceInsufficient = false;
const byte demoInitialBalance = 20;
bool isDemoCard = false;
byte demoBalance = demoInitialBalance;

enum DemoScreenType {
  DEMO_SCREEN_NONE,
  DEMO_SCREEN_PAY,
  DEMO_SCREEN_RECHARGE,
  DEMO_SCREEN_QUERY,
  DEMO_SCREEN_ERROR,
  DEMO_SCREEN_CLEARED
};

DemoScreenType demoScreen = DEMO_SCREEN_NONE;

// 防重复扣费 / 成功页显示保持期（1.5s 内 autoCheck 不响应卡片事件）
bool cardLastExist = false;
bool processed = false;
const unsigned long SCREEN_HOLD_MS = 1500;
unsigned long screenHoldUntil = 0;

// 待放卡操作（状态机：替代旧版 while(!readCardOnce()) 阻塞死循环）
enum PendingOp {
  OP_NONE,
  OP_AUTH,
  OP_RECHARGE,
  OP_QUERY,
  OP_DELAUTH
};
PendingOp pendingOp = OP_NONE;
int pendingAmount = -1;   // 协议侧充值预设金额（>0 协议直充；<0 走旧 waitingInput）

// 模式
bool inAuthMode = false;
bool waitingInput = false;
int inputTarget = 0;
bool showRechargeSuccessScreen = false;
bool showCardClearedScreen = false;
int lastRechargeAmount = 0;

// 白名单
String authCards[20];
int authCount = 0;

// 卡片在场标记
bool cardPresent = false;
String lastUID = "";

// 串口行缓冲（用于按 \n 切行 + 区分协议帧/旧数字命令）
String serialLineBuf = "";

// ===================== CRC-16-CCITT 协议层 =====================
// poly=0x1021, init=0xFFFF (CCITT-FALSE / XMODEM 变种)
uint16_t crc16_ccitt(const char *s, size_t n) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < n; i++) {
    crc ^= (uint16_t)(uint8_t)s[i] << 8;
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : (crc << 1);
  }
  return crc;
}

void emitEvent(const String &body) {
  String full = "EVT,";
  full += body;
  uint16_t crc = crc16_ccitt(full.c_str(), full.length());
  char crcStr[8];
  snprintf(crcStr, sizeof(crcStr), "%04X", crc);
  Serial.print('$');
  Serial.print(full);
  Serial.print('*');
  Serial.println(crcStr);
}

long kvGetInt(const String &kvs, const String &key, long defaultVal) {
  String needle = key + "=";
  int idx = kvs.indexOf(needle);
  if (idx < 0) return defaultVal;
  int valStart = idx + needle.length();
  int valEnd = kvs.indexOf(',', valStart);
  String valStr = (valEnd < 0) ? kvs.substring(valStart) : kvs.substring(valStart, valEnd);
  return valStr.toInt();
}

inline String demoFlag() { return isDemoCard ? F("1") : F("0"); }

// ===================== OLED =====================
void showWelcome() {
  u8g.setFont(u8g_font_9x15);
  int x = (128 - u8g.getStrWidth("WELCOME")) / 2;
  u8g.drawStr(x, 32, "WELCOME");
}

void showError() {
  u8g.setFont(u8g_font_9x15);
  int x = (128 - u8g.getStrWidth("ERROR")) / 2;
  u8g.drawStr(x, 32, "ERROR");
}

void showPlaceCard(const char *opLabel) {
  u8g.setFont(u8g_font_9x15);
  int x = (128 - u8g.getStrWidth("PLACE CARD")) / 2;
  u8g.drawStr(x, 28, "PLACE CARD");
  u8g.setFont(u8g_font_5x8);
  x = (128 - u8g.getStrWidth(opLabel)) / 2;
  u8g.drawStr(x, 50, opLabel);
}

void showCardInfo(String uid, byte bal, byte fee) {
  // UID 用小字体（hex 可能 8/14/20 字符），余额/车费保留大字体便于阅读
  u8g.setFont(u8g_font_5x8);
  u8g.drawStr(0, 12, "Card:");
  u8g.drawStr(30, 12, uid.c_str());

  u8g.setFont(u8g_font_9x15);
  u8g.drawStr(0, 35, "Balance:");
  u8g.drawStr(72, 35, String(bal).c_str());

  u8g.drawStr(0, 55, "Fee:");
  if (isBalanceInsufficient)
    u8g.drawStr(40, 55, "ERR");
  else
    u8g.drawStr(40, 55, String(fee).c_str());
}

void showRechargeSuccess(String uid, byte bal, int amount) {
  u8g.setFont(u8g_font_5x8);
  int x = (128 - u8g.getStrWidth("RECHARGE OK")) / 2;
  u8g.drawStr(x, 10, "RECHARGE OK");
  u8g.drawStr(0, 26, "Card:");
  u8g.drawStr(30, 26, uid.c_str());
  u8g.drawStr(0, 42, "Balance:");
  u8g.drawStr(48, 42, String(bal).c_str());
  u8g.drawStr(0, 58, "Amount:");
  u8g.drawStr(42, 58, String(amount).c_str());
}

void showCardCleared(String uid) {
  u8g.setFont(u8g_font_5x8);
  int x = (128 - u8g.getStrWidth("CARD CLEARED")) / 2;
  u8g.drawStr(x, 10, "CARD CLEARED");
  u8g.drawStr(0, 28, "Card:");
  u8g.drawStr(30, 28, uid.c_str());
  u8g.drawStr(0, 44, "Balance: 0");
  u8g.drawStr(0, 58, "Auth: removed");
}

void showDemoPage(const char *title, String uid, byte bal, int amount, const char *amountLabel) {
  u8g.setFont(u8g_font_5x8);
  int x = (128 - u8g.getStrWidth(title)) / 2;
  u8g.drawStr(x, 10, title);
  u8g.drawStr(0, 26, "Card:");
  u8g.drawStr(30, 26, uid.c_str());
  u8g.drawStr(0, 42, "Balance:");
  u8g.drawStr(48, 42, String(bal).c_str());
  u8g.drawStr(0, 58, amountLabel);
  u8g.drawStr(42, 58, String(amount).c_str());
}

void showDemoError(String uid) {
  u8g.setFont(u8g_font_5x8);
  int x = (128 - u8g.getStrWidth("DEMO ONLY UID")) / 2;
  u8g.drawStr(x, 10, "DEMO ONLY UID");
  u8g.drawStr(0, 30, "Card:");
  u8g.drawStr(30, 30, uid.c_str());
  u8g.drawStr(0, 50, "Preset data shown");
}

void showMenuOnce() {
  Serial.println("\n==================== 公交刷卡系统 ====================");
  Serial.println("协议帧：$CMD,<TYPE>[,k=v...]*<CRC4>");
  Serial.println("旧数字命令仍可用：");
  Serial.println("0 — 取消当前放卡等待");
  Serial.println("1 — 返回首页");
  Serial.println("2 — 授权当前卡");
  Serial.println("3 — 充值当前卡");
  Serial.println("4 — 查询卡余额");
  Serial.println("5 — 修改单次车费");
  Serial.println("6 — 清空当前卡（清零余额+删权）");
  Serial.println("7 — 重置系统");
  Serial.println("======================================================");
}

// ===================== UID 编码：16 进制大写，兼容 4/7/10 字节 =====================
String getCardUID() {
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  return uid;
}

// ===================== 读写余额 =====================
bool readBalance(byte &val) {
  MFRC522::MIFARE_Key key;
  for (byte i = 0; i < 6; i++) key.keyByte[i] = 0xFF;
  MFRC522::StatusCode status = rfid.PCD_Authenticate(
    MFRC522::PICC_CMD_MF_AUTH_KEY_A, dataBlock, &key, &rfid.uid
  );
  if (status != MFRC522::STATUS_OK) return false;

  byte buf[18];
  byte len = 18;
  status = rfid.MIFARE_Read(dataBlock, buf, &len);
  if (status != MFRC522::STATUS_OK) return false;
  val = buf[0];
  return true;
}

bool writeBalance(byte val) {
  MFRC522::MIFARE_Key key;
  for (byte i = 0; i < 6; i++) key.keyByte[i] = 0xFF;
  MFRC522::StatusCode status = rfid.PCD_Authenticate(
    MFRC522::PICC_CMD_MF_AUTH_KEY_A, dataBlock, &key, &rfid.uid
  );
  if (status != MFRC522::STATUS_OK) return false;

  byte buf[16] = {val};
  status = rfid.MIFARE_Write(dataBlock, buf, 16);
  return (status == MFRC522::STATUS_OK);
}

// ===================== 稳定读卡 =====================
bool readCardOnce() {
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  delay(10);

  if (!rfid.PICC_IsNewCardPresent()) return false;
  if (!rfid.PICC_ReadCardSerial())   return false;

  currentUID = getCardUID();
  // readBalance 失败：可能是非 MIFARE Classic 或非默认 key，统一当作 demo 卡演示
  if (!readBalance(balance)) {
    isDemoCard = true;
    balance = demoBalance;
    cardPresent = true;
    lastUID = currentUID;
    return true;
  }
  isDemoCard = false;
  cardPresent = true;
  lastUID = currentUID;
  return true;
}

// 用 WUPA 检测卡是否在场（WUPA 0x52 能唤醒 HALT 卡，REQA 不行）
bool checkCardPresent() {
  byte bufferATQA[2];
  byte bufferSize = sizeof(bufferATQA);
  MFRC522::StatusCode s = rfid.PICC_WakeupA(bufferATQA, &bufferSize);
  if (s != MFRC522::STATUS_OK && s != MFRC522::STATUS_COLLISION) return false;
  rfid.PICC_HaltA();
  return true;
}

void haltCard() {
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// 卡离开后清理"当前卡"相关状态
void resetCardState() {
  cardPresent = false;
  currentUID = "";
  processed = false;
  cardLastExist = false;
  isDemoCard = false;
  demoScreen = DEMO_SCREEN_NONE;
  showRechargeSuccessScreen = false;
  showCardClearedScreen = false;
  lastRechargeAmount = 0;
  isBalanceInsufficient = false;
  haltCard();
  emitEvent("LEFT");
}

// 标记当前结果页保持 1.5 秒 + 已处理（防重复扣费）
void markScreenHold() {
  processed = true;
  screenHoldUntil = millis() + SCREEN_HOLD_MS;
}

// ===================== 权限 =====================
bool isAuthorized(String uid) {
  for (int i = 0; i < authCount; i++)
    if (authCards[i] == uid) return true;
  return false;
}

void addAuth(String uid) {
  for (int i = 0; i < authCount; i++)
    if (authCards[i] == uid) {
      Serial.println("✅ 已授权");
      return;
    }
  if (authCount < 20) authCards[authCount++] = uid;
  Serial.println("✅ 授权成功：" + uid);
}

void delAuth(String uid) {
  int idx = -1;
  for (int i = 0; i < authCount; i++)
    if (authCards[i] == uid) { idx = i; break; }
  if (idx < 0) { Serial.println("（卡片不在白名单中）"); return; }
  for (int i = idx; i < authCount-1; i++) authCards[i] = authCards[i+1];
  authCount--;
  Serial.println("✅ 已删除");
}

void resetAll() {
  currentUID = "";
  lastUID = "";
  balance = 0;
  fare = 1;
  demoBalance = demoInitialBalance;
  isDemoCard = false;
  demoScreen = DEMO_SCREEN_NONE;
  showRechargeSuccessScreen = false;
  showCardClearedScreen = false;
  lastRechargeAmount = 0;
  authCount = 0;
  isBalanceInsufficient = false;
  cardPresent = false;
  cardLastExist = false;
  processed = false;
  inAuthMode = false;
  waitingInput = false;
  inputTarget = 0;
  pendingOp = OP_NONE;
  pendingAmount = -1;
  screenHoldUntil = 0;
  haltCard();   // 卡仍在场时 HALT 它，避免下一轮 autoCheck 立刻重扣
  Serial.println("🔄 系统重置");
  emitEvent("RESET");
}

// ===================== 处理放卡后的指令（state machine handler）=====================
void handlePendingOp() {
  switch (pendingOp) {
    case OP_AUTH:
      addAuth(currentUID);
      emitEvent("AUTH,UID=" + currentUID + ",DEMO=" + demoFlag());
      pendingOp = OP_NONE;
      markScreenHold();
      haltCard();
      break;

    case OP_RECHARGE:
      if (!isAuthorized(currentUID)) {
        Serial.println("❌ 无权限");
        emitEvent("ERR,CODE=NOAUTH,UID=" + currentUID);
        if (isDemoCard) demoScreen = DEMO_SCREEN_ERROR;
        pendingOp = OP_NONE;
        pendingAmount = -1;
        markScreenHold();
        haltCard();
      } else if (pendingAmount > 0) {
        // 协议侧：金额已带在 CMD 帧里，直接充
        int amt = pendingAmount;
        if (isDemoCard) {
          if ((uint16_t)demoBalance + (uint16_t)amt > 255) {
            Serial.println("❌ 演示卡余额超过 255 上限，未充值");
            emitEvent("ERR,CODE=OVERFLOW,UID=" + currentUID + ",DEMO=1");
            demoScreen = DEMO_SCREEN_ERROR;
          } else {
            demoBalance += (byte)amt;
            balance = demoBalance;
            demoScreen = DEMO_SCREEN_RECHARGE;
            lastRechargeAmount = amt;
            Serial.println("演示卡：无法写卡，显示预设充值结果");
            Serial.println("✅ 充值成功：" + String(balance));
            emitEvent("RCHG,UID=" + currentUID + ",BAL=" + String(balance) + ",AMT=" + String(amt) + ",DEMO=1");
          }
        } else {
          if ((uint16_t)balance + (uint16_t)amt > 255) {
            Serial.println("❌ 余额超过 255 上限，未写卡");
            emitEvent("ERR,CODE=OVERFLOW,UID=" + currentUID + ",DEMO=0");
          } else {
            balance += (byte)amt;
            writeBalance(balance);
            showRechargeSuccessScreen = true;
            lastRechargeAmount = amt;
            Serial.println("✅ 充值成功：" + String(balance));
            emitEvent("RCHG,UID=" + currentUID + ",BAL=" + String(balance) + ",AMT=" + String(amt) + ",DEMO=0");
          }
        }
        pendingOp = OP_NONE;
        pendingAmount = -1;
        markScreenHold();
        haltCard();
      } else {
        // 旧数字命令侧：进 waitingInput 等输入金额
        Serial.print("输入金额：");
        waitingInput = true;
        inputTarget = 1;
        pendingOp = OP_NONE;
      }
      break;

    case OP_QUERY:
      if (isAuthorized(currentUID)) {
        if (isDemoCard) {
          balance = demoBalance;
          demoScreen = DEMO_SCREEN_QUERY;
          Serial.println("演示卡：无法读卡内余额，显示预设查询结果");
        }
        Serial.println("💰 余额：" + String(balance));
        emitEvent("QUERY,UID=" + currentUID + ",BAL=" + String(balance) + ",DEMO=" + demoFlag());
      } else {
        Serial.println("❌ 无权限");
        emitEvent("ERR,CODE=NOAUTH,UID=" + currentUID);
        if (isDemoCard) demoScreen = DEMO_SCREEN_ERROR;
      }
      pendingOp = OP_NONE;
      markScreenHold();
      haltCard();
      break;

    case OP_DELAUTH: {
      bool cleared = false;
      if (isDemoCard) {
        demoBalance = 0;
        balance = 0;
        cleared = true;
        demoScreen = DEMO_SCREEN_CLEARED;
        Serial.println("演示卡：内存余额已清零");
      } else if (writeBalance(0)) {
        balance = 0;
        cleared = true;
        showCardClearedScreen = true;
        Serial.println("✅ 卡余额已清零");
      } else {
        Serial.println("⚠️ 写卡失败：余额未能清零");
        emitEvent("ERR,CODE=WRITE_FAIL,UID=" + currentUID);
      }
      if (isAuthorized(currentUID)) {
        delAuth(currentUID);
      } else if (cleared) {
        Serial.println("（该卡本不在白名单）");
      }
      if (cleared) {
        emitEvent("CLR,UID=" + currentUID + ",DEMO=" + demoFlag());
      }
      pendingOp = OP_NONE;
      markScreenHold();
      haltCard();
    } break;

    default:
      pendingOp = OP_NONE;
      break;
  }
}

// ===================== 自动扣费 =====================
void autoCheck() {
  if (inAuthMode || waitingInput) return;

  unsigned long now = millis();
  // (a) 显示保持期内：暂不处理任何卡片事件
  if (now < screenHoldUntil) return;

  // (b) 已处理过的卡仍在场：用 WUPA 检测离开
  if (cardPresent && processed) {
    if (!checkCardPresent()) {
      resetCardState();
    }
    return;
  }

  // (c) 检测新卡
  if (!readCardOnce()) return;

  Serial.println("\n------------------------");
  Serial.println("卡号：" + currentUID);
  cardLastExist = true;

  // 待放卡操作优先（状态机分发）
  if (pendingOp != OP_NONE) {
    handlePendingOp();
    return;
  }

  // 正常扣费流程
  if (isDemoCard) {
    showRechargeSuccessScreen = false;
    if (demoBalance < fare) {
      isBalanceInsufficient = true;
      demoScreen = DEMO_SCREEN_ERROR;
      Serial.println("演示卡：无法读写卡内余额，显示预设余额不足页面");
      Serial.println("❌ 演示余额不足");
      emitEvent("ERR,CODE=INSUF,UID=" + currentUID + ",BAL=" + String(demoBalance) + ",DEMO=1");
    } else {
      isBalanceInsufficient = false;
      demoBalance -= fare;
      balance = demoBalance;
      demoScreen = DEMO_SCREEN_PAY;
      Serial.println("演示卡：仅识别卡号，已切换到预设扣费页面");
      Serial.println("✅ 演示扣费成功，余额：" + String(balance));
      emitEvent("PAY,UID=" + currentUID + ",BAL=" + String(balance) + ",FEE=" + String(fare) + ",DEMO=1");
    }
    markScreenHold();
    haltCard();
    return;
  }

  if (!isAuthorized(currentUID)) {
    Serial.println("❌ 无权限");
    emitEvent("ERR,CODE=NOAUTH,UID=" + currentUID);
    isBalanceInsufficient = false;
    markScreenHold();
    haltCard();
    return;
  }

  if (balance < fare) {
    isBalanceInsufficient = true;
    Serial.println("❌ 余额不足");
    emitEvent("ERR,CODE=INSUF,UID=" + currentUID + ",BAL=" + String(balance) + ",DEMO=0");
  } else {
    isBalanceInsufficient = false;
    balance -= fare;
    writeBalance(balance);
    Serial.println("✅ 扣费成功，余额：" + String(balance));
    emitEvent("PAY,UID=" + currentUID + ",BAL=" + String(balance) + ",FEE=" + String(fare) + ",DEMO=0");
  }
  markScreenHold();
  haltCard();
}

// ===================== 协议帧分发 =====================
void dispatchCmd(const String &type, const String &kvs) {
  if (type == "RESET") {
    resetAll();   // 内部 emit RESET
  } else if (type == "CANCEL") {
    bool had = pendingOp != OP_NONE;
    pendingOp = OP_NONE;
    pendingAmount = -1;
    emitEvent("CANCEL");
    if (had) Serial.println("✅ 已取消放卡等待");
  } else if (type == "AUTH") {
    pendingOp = OP_AUTH;
    Serial.println("\n放卡授权...（协议）");
    emitEvent("WAIT,OP=AUTH");
  } else if (type == "QUERY") {
    pendingOp = OP_QUERY;
    Serial.println("\n放卡查询...（协议）");
    emitEvent("WAIT,OP=QUERY");
  } else if (type == "CLR") {
    pendingOp = OP_DELAUTH;
    Serial.println("\n放卡清空...（协议）");
    emitEvent("WAIT,OP=CLR");
  } else if (type == "RCHG") {
    long amt = kvGetInt(kvs, "AMT", -1);
    if (amt <= 0 || amt > 255) {
      Serial.println("❌ 协议侧充值金额无效");
      emitEvent("ERR,CODE=BAD_AMT");
      return;
    }
    pendingOp = OP_RECHARGE;
    pendingAmount = (int)amt;
    Serial.println("\n放卡充值（金额 " + String(amt) + "）...（协议）");
    emitEvent("WAIT,OP=RCHG");
  } else if (type == "FARE") {
    long val = kvGetInt(kvs, "VAL", -1);
    if (val < 0 || val > 255) {
      Serial.println("❌ 协议侧车费值无效");
      emitEvent("ERR,CODE=BAD_FARE");
      return;
    }
    fare = (byte)val;
    showRechargeSuccessScreen = false;
    lastRechargeAmount = 0;
    Serial.println("✅ 车费：" + String(fare));
    emitEvent("FARE,VAL=" + String(fare));
  } else {
    emitEvent("ERR,CODE=UNKNOWN_CMD");
  }
}

void handleProtocolFrame(const String &line) {
  // line 形如：$CMD,RCHG,AMT=10*ABCD
  int star = line.lastIndexOf('*');
  if (star < 0 || line.length() - star != 5) {
    emitEvent("ERR,CODE=BAD_CRC");
    return;
  }
  String body = line.substring(1, star);          // 去掉前 '$' 和 '*XXXX'
  String crcHex = line.substring(star + 1);
  uint16_t expected = crc16_ccitt(body.c_str(), body.length());
  uint16_t got = (uint16_t)strtoul(crcHex.c_str(), NULL, 16);
  if (expected != got) {
    emitEvent("ERR,CODE=BAD_CRC");
    return;
  }
  if (!body.startsWith("CMD,")) {
    emitEvent("ERR,CODE=UNKNOWN_CMD");
    return;
  }
  String payload = body.substring(4);             // 跳过 "CMD,"
  int firstComma = payload.indexOf(',');
  String type = (firstComma < 0) ? payload : payload.substring(0, firstComma);
  String kvs  = (firstComma < 0) ? String("") : payload.substring(firstComma + 1);
  dispatchCmd(type, kvs);
}

// ===================== 旧数字命令（兼容串口监视器手动调试）=====================
void handleLegacyLine(const String &line) {
  if (waitingInput) {
    long val = line.toInt();
    if (inputTarget == 1) {
      // 充值：byte 范围 1-255，且不能让余额溢出 255
      if (val <= 0 || val > 255) {
        Serial.println("❌ 金额应在 1-255");
        emitEvent("ERR,CODE=BAD_AMT");
        val = 0;
      } else if (isDemoCard) {
        if ((uint16_t)demoBalance + (uint16_t)val > 255) {
          Serial.println("❌ 演示卡余额超过 255 上限，未充值");
          emitEvent("ERR,CODE=OVERFLOW,UID=" + currentUID + ",DEMO=1");
          val = 0;
          demoScreen = DEMO_SCREEN_ERROR;
        } else {
          demoBalance += (byte)val;
          balance = demoBalance;
          demoScreen = DEMO_SCREEN_RECHARGE;
          Serial.println("演示卡：无法写卡，显示预设充值结果");
          Serial.println("✅ 充值成功：" + String(balance));
          emitEvent("RCHG,UID=" + currentUID + ",BAL=" + String(balance) + ",AMT=" + String(val) + ",DEMO=1");
        }
      } else {
        if ((uint16_t)balance + (uint16_t)val > 255) {
          Serial.println("❌ 余额超过 255 上限，未写卡");
          emitEvent("ERR,CODE=OVERFLOW,UID=" + currentUID + ",DEMO=0");
          val = 0;
        } else {
          balance += (byte)val;
          writeBalance(balance);
          showRechargeSuccessScreen = true;
          Serial.println("✅ 充值成功：" + String(balance));
          emitEvent("RCHG,UID=" + currentUID + ",BAL=" + String(balance) + ",AMT=" + String(val) + ",DEMO=0");
        }
      }
      lastRechargeAmount = (int)val;
      markScreenHold();
      haltCard();
    } else if (inputTarget == 2) {
      if (val < 0 || val > 255) {
        Serial.println("❌ 车费应在 0-255");
        emitEvent("ERR,CODE=BAD_FARE");
      } else {
        fare = (byte)val;
        showRechargeSuccessScreen = false;
        lastRechargeAmount = 0;
        if (isDemoCard) demoScreen = DEMO_SCREEN_QUERY;
        Serial.println("✅ 车费：" + String(fare));
        emitEvent("FARE,VAL=" + String(fare));
      }
    }
    waitingInput = false;
    inputTarget = 0;
    return;
  }

  int cmd = line.toInt();
  switch (cmd) {
    case 0:
      if (pendingOp != OP_NONE) {
        pendingOp = OP_NONE;
        pendingAmount = -1;
        Serial.println("✅ 已取消放卡等待");
        emitEvent("CANCEL");
      } else {
        Serial.println("(无可取消的操作)");
      }
      break;
    case 1:
      resetAll();
      Serial.println("📌 首页");
      break;
    case 2:
      pendingOp = OP_AUTH;
      Serial.println("\n放卡授权...（输入 0 取消）");
      emitEvent("WAIT,OP=AUTH");
      break;
    case 3:
      pendingOp = OP_RECHARGE;
      pendingAmount = -1;   // 旧数字命令走 waitingInput 路径
      Serial.println("\n放卡充值...（输入 0 取消）");
      emitEvent("WAIT,OP=RCHG");
      break;
    case 4:
      pendingOp = OP_QUERY;
      Serial.println("\n放卡查询...（输入 0 取消）");
      emitEvent("WAIT,OP=QUERY");
      break;
    case 5:
      Serial.print("\n新车费：");
      waitingInput = true;
      inputTarget = 2;
      break;
    case 6:
      pendingOp = OP_DELAUTH;
      Serial.println("\n放卡清空...（输入 0 取消）");
      emitEvent("WAIT,OP=CLR");
      break;
    case 7:
      resetAll();
      break;
    default:
      Serial.println("❌ 无效指令");
      emitEvent("ERR,CODE=UNKNOWN_CMD");
      break;
  }
}

// ===================== 串口指令 =====================
void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (serialLineBuf.length() < 128) serialLineBuf += c;
      continue;
    }
    String line = serialLineBuf;
    serialLineBuf = "";
    line.trim();
    if (line.length() == 0) continue;
    if (line.startsWith("$CMD,")) handleProtocolFrame(line);
    else handleLegacyLine(line);
  }
}

// ===================== setup =====================
void setup() {
  Serial.begin(115200);
  SPI.begin();
  rfid.PCD_Init();
  rfid.PCD_AntennaOn();
  Serial.println("公交刷卡系统启动 ✅");
  showMenuOnce();
  emitEvent("BOOT,VER=1");
}

// ===================== loop =====================
void loop() {
  u8g.firstPage();
  do {
    if (cardPresent) {
      if (isDemoCard) {
        switch (demoScreen) {
          case DEMO_SCREEN_PAY:
            showDemoPage("DEMO PAY OK", currentUID, balance, fare, "Fee:");
            break;
          case DEMO_SCREEN_RECHARGE:
            showDemoPage("DEMO TOPUP OK", currentUID, balance, lastRechargeAmount, "Topup:");
            break;
          case DEMO_SCREEN_QUERY:
            showDemoPage("DEMO QUERY", currentUID, balance, fare, "Fee:");
            break;
          case DEMO_SCREEN_ERROR:
            showDemoError(currentUID);
            break;
          case DEMO_SCREEN_CLEARED:
            showCardCleared(currentUID);
            break;
          default:
            showDemoPage("DEMO CARD", currentUID, balance, fare, "Fee:");
            break;
        }
      } else if (showCardClearedScreen)
        showCardCleared(currentUID);
      else if (showRechargeSuccessScreen)
        showRechargeSuccess(currentUID, balance, lastRechargeAmount);
      else if (!isAuthorized(currentUID))
        showError();
      else
        showCardInfo(currentUID, balance, fare);
    } else if (pendingOp != OP_NONE) {
      const char *label = "";
      switch (pendingOp) {
        case OP_AUTH:     label = "FOR AUTH";     break;
        case OP_RECHARGE: label = "FOR RECHARGE"; break;
        case OP_QUERY:    label = "FOR QUERY";    break;
        case OP_DELAUTH:  label = "FOR CLEAR";    break;
        default: break;
      }
      showPlaceCard(label);
    } else {
      showWelcome();
    }
  } while (u8g.nextPage());

  autoCheck();
  handleSerial();
}
