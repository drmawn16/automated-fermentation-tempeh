/*
  ====================================================================
  SISTEM FERMENTASI TEMPE PINTAR - ESP32-B (HMI: LCD, RFID & KEYPAD)
  - Kartu RFID Terdaftar: D5200805, AD0B76E7
  - PIN Cadangan Keypad : 1234 diikuti tombol #
  - Kontrol Manual      : 1=Heater, 2=Kipas, 3=Servo, 4=Mute Alarm, D=Auto
  - Keypad             : Matriks 4x4 standar
  ====================================================================
*/
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <SPI.h>
#include <MFRC522.h>
#include <Keypad.h>

LiquidCrystal_I2C lcd(0x27, 16, 2);

// ---------------------- RFID RC522 ----------------------
#define PIN_RST  0xFF
#define PIN_SS   5
MFRC522 rfid(PIN_SS, PIN_RST);

// Daftar UID Kartu Operator yang Diizinkan
const String KARTU_TERDAFTAR[] = {"D5200805","AD0B76E7"};
const int JUMLAH_KARTU = 2;

// ---------------------- KEYPAD (MATRIKS 4x4 STANDAR) ----------------------
const String PIN_OPERATOR = "1234";
String inputPin = "";

const byte BARIS = 4, KOLOM = 4;
char keymap[BARIS][KOLOM] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};
byte pinBaris[BARIS] = {32, 33, 25, 26};
byte pinKolom[KOLOM] = {27, 14, 13, 4};
Keypad keypad = Keypad(makeKeymap(keymap), pinBaris, pinKolom, BARIS, KOLOM);

// ---------------------- UART KE ESP32-A ----------------------
#define RX2_PIN  16
#define TX2_PIN  17

String suhuStr = "--.-", humStr = "--", pintuStr = "TUTUP";
String modeStr = "AUTO", alarmStr = "AMAN", wifiStr = "OFF";
String hStr = "0", kStr = "0", sStr = "0";

bool tampilNotif = false;
unsigned long waktuNotif = 0;

bool cekKartuValid(String uid) {
  for (int i = 0; i < JUMLAH_KARTU; i++) {
    if (uid == KARTU_TERDAFTAR[i]) return true;
  }
  return false;
}

void tampilkanPesanSementara(String baris1, String baris2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(baris1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(baris2.substring(0, 16));
  tampilNotif = true;
  waktuNotif = millis();
}

void segarkanLayarUtama() {
  if (tampilNotif) return;

  lcd.setCursor(0, 0);
  if (alarmStr == "PAKSA") {
    lcd.print("!! PINTU PAKSA !!");
    lcd.setCursor(0, 1);
    lcd.print("TAP RFID / PIN! ");
    return;
  }

  // Baris 1: Suhu, Kelembapan, Status Wi-Fi
  String b1 = "T:" + suhuStr + "C H:" + humStr + "% W:" + (wifiStr == "ON" ? "Y" : "N");
  while (b1.length() < 16) b1 += " ";
  lcd.print(b1.substring(0, 16));

  // Baris 2: Mode, Pintu, atau Status Aktuator saat Manual
  lcd.setCursor(0, 1);
  String b2 = "";
  if (modeStr == "AUTO") {
    b2 = "AUTO | PNT:" + pintuStr;
  } else {
    b2 = "MAN H:" + hStr + " K:" + kStr + " V:" + (sStr == "50" ? "B" : "T");
  }
  while (b2.length() < 16) b2 += " ";
  lcd.print(b2.substring(0, 16));
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("FERMENTASI TEMPE");
  lcd.setCursor(0, 1);
  lcd.print("Menghubungkan...");

  SPI.begin(18, 19, 23, 5);
  delay(50);
  rfid.PCD_Init();
}

void loop() {
  // Kembalikan layar utama setelah pesan notifikasi 2.5 detik
  if (tampilNotif && (millis() - waktuNotif >= 2500)) {
    tampilNotif = false;
    segarkanLayarUtama();
  }

  // 1. Terima Data Status dari ESP32-A
  if (Serial2.available()) {
    String rx = Serial2.readStringUntil('\n');
    rx.trim();

    if (rx.startsWith("MSG|")) {
      int p1 = rx.indexOf('|');
      int p2 = rx.indexOf('|', p1 + 1);
      if (p2 > p1) {
        tampilkanPesanSementara(rx.substring(p1 + 1, p2), rx.substring(p2 + 1));
      }
    }
    else if (rx.startsWith("DATA|")) {
      // Format: DATA|suhu|hum|pintu|heater|kipas|servo|mode|alarm|wifi
      int idx[10];
      int pos = 0;
      for (int i = 0; i < 9; i++) {
        idx[i] = rx.indexOf('|', pos);
        pos = idx[i] + 1;
      }
      if (idx[8] > 0) {
        suhuStr  = rx.substring(idx[0] + 1, idx[1]);
        humStr   = rx.substring(idx[1] + 1, idx[2]);
        pintuStr = rx.substring(idx[2] + 1, idx[3]);
        hStr     = rx.substring(idx[3] + 1, idx[4]);
        kStr     = rx.substring(idx[4] + 1, idx[5]);
        sStr     = rx.substring(idx[5] + 1, idx[6]);
        modeStr  = rx.substring(idx[6] + 1, idx[7]);
        alarmStr = rx.substring(idx[7] + 1, idx[8]);
        wifiStr  = rx.substring(idx[8] + 1);
        segarkanLayarUtama();
      }
    }
  }

  // 2. Cek Tap Kartu RFID
  if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
    String uid = "";
    for (byte i = 0; i < rfid.uid.size; i++) {
      if (rfid.uid.uidByte[i] < 0x10) uid += "0";
      uid += String(rfid.uid.uidByte[i], HEX);
    }
    uid.toUpperCase();

    if (cekKartuValid(uid)) {
      Serial2.println("AUTH_OK:RFID_" + uid);
      tampilkanPesanSementara("KARTU VALID!", "UID: " + uid);
    } else {
      Serial2.println("AUTH_FAIL:RFID_" + uid);
      tampilkanPesanSementara("KARTU DITOLAK!", "UID: " + uid);
    }
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
  }

  // 3. Cek Input Keypad
  char key = keypad.getKey();
  if (key) {
    if (modeStr == "AUTO") {
      // Saat AUTO, keypad digunakan untuk memasukkan PIN (1234#)
      if (key == '#') {
        if (inputPin == PIN_OPERATOR) {
          Serial2.println("AUTH_OK:PIN_KEYPAD");
          tampilkanPesanSementara("PIN BENAR!", "Membuka Akses...");
        } else {
          Serial2.println("AUTH_FAIL:PIN_SALAH");
          tampilkanPesanSementara("PIN SALAH!", "Coba Lagi...");
        }
        inputPin = "";
      } else if (key >= '1' && key <= '4') {
        inputPin += key;
        if (inputPin.length() > 6) inputPin = "";
        String bintang = "";
        for (unsigned int i = 0; i < inputPin.length(); i++) bintang += "*";
        tampilkanPesanSementara("MASUKKAN PIN:", bintang + " (#=OK)");
      }
    } else {
      // Saat MANUAL, tombol keypad langsung mengontrol aktuator
      Serial2.println("KEY:" + String(key));
    }
  }
}