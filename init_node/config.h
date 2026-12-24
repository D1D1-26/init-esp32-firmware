// Pin dan pengaturan tetap Node #1. Wi-Fi, alamat broker, dan API key TIDAK ditulis di sini:
// semuanya disimpan di memori NVS ESP32 lewat perintah Serial (ketik "help" di Serial Monitor 115200).
#pragma once

#define FW_VERSION "1.3"

#define PIN_DHT_INLET 4
#define PIN_DHT_OUTLET 27
#define PIN_PZEM_RX 16  // RX2 <- TX PZEM (langsung, jadi PZEM wajib diberi 3,3 V, bukan 5 V)
#define PIN_PZEM_TX 17  // TX2 -> RX PZEM
#define PIN_SD_CS 5     // SPI: SCK 18, MISO 19, MOSI 23
#define OLED_ADDR 0x3C  // I2C: SDA 21, SCL 22

#define ROC_WINDOW_S 60       // rentang waktu untuk menghitung laju suhu
#define ROC_HITS 4            // berapa kali berturut-turut suhu naik cepat sebelum dianggap alarm
#define PZEM_TRIES 3          // berapa kali PZEM dicoba sebelum dianggap AC padam
#define BATCH_LINES 8         // jumlah data per file antrean MicroSD
#define RAM_QUEUE_MAX 600     // cadangan di RAM jika MicroSD gagal (30 menit)
#define SD_RETRY_MS 120000    // jeda mencoba lagi MicroSD yang gagal
#define WIFI_RETRY_MS 12000   // jeda mencoba lagi Wi-Fi yang putus
#define LOCAL_UTC_OFFSET_S (7 * 3600)  // jam di OLED: WIB. Data yang dikirim tetap UTC
