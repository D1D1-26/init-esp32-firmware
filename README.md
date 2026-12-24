# Firmware ESP32 INIT

Firmware untuk node pemantau suhu dan listrik ruang server. ESP32 membaca dua DHT22 dan satu PZEM-004T setiap 3 detik, menampilkan status di OLED, lalu mengirim data ke broker MQTT lewat TLS-PSK.

Repo ini hanya berisi kode ESP32. Broker, layanan AI, dan dashboard ada di paket kode lengkap yang dikumpulkan terpisah.

- Versi firmware: 1.3
- Mata kuliah: Internet of Things, Universitas Internasional Batam
- Kelompok INIT: Hadi Kusuma Dinata (2532024) dan Syahputra Ramdani (2532023)

## Isi

| Berkas | Isi |
|---|---|
| `init_node/init_node.ino` | Program utama |
| `init_node/config.h` | Nomor pin dan pengaturan tetap |
| `docs/RANGKAIAN.png` | Gambar rangkaian |

## Rangkaian

| Alat | Pin alat | Pin ESP32 | Catu |
|---|---|---|---|
| DHT22 inlet | DATA | GPIO 4 | 3,3 V |
| DHT22 outlet | DATA | GPIO 27 | 3,3 V |
| OLED SSD1306 (0x3C) | SDA, SCL | GPIO 21, 22 | 3,3 V |
| MicroSD | CS, SCK, MISO, MOSI | GPIO 5, 18, 19, 23 | 5 V (modul tanpa regulator: 3,3 V) |
| PZEM-004T v3 | TX, RX | GPIO 16, 17 | 3,3 V |

Semua GND disatukan. Sisi serial PZEM-004T wajib diberi 3,3 V, karena TX-nya tersambung langsung ke ESP32 dan GPIO hanya tahan 3,3 V.

![Rangkaian node](docs/RANGKAIAN.png)

> **Bahaya 220 V.** Terminal AC pada PZEM-004T bertegangan mematikan. Pasang kabel AC hanya saat steker dicabut, lalu tutup terminalnya dengan kotak isolasi.

## Kompilasi

Firmware sudah dicoba dikompilasi dengan versi berikut:

| Paket | Versi |
|---|---|
| Arduino core `esp32` (Espressif) | 3.3.12 |
| Adafruit GFX Library | 2.0.1 |
| Adafruit SSD1306 | 2.5.18 |
| ArduinoJson | 7.4.3 |
| DHT sensor library | 1.4.7 |
| PZEM004Tv30 | 1.2.1 |
| PubSubClient | 2.8.0 |

Core 4.0.0 belum bisa dipakai, karena `mbedtls/sha256.h` tidak ditemukan.

**Arduino IDE:** buka `init_node/init_node.ino`, pilih board **ESP32 Dev Module**, lalu unggah.

**Arduino CLI:**

```bash
arduino-cli core install esp32:esp32@3.3.12
arduino-cli lib install "Adafruit GFX Library" "Adafruit SSD1306" ArduinoJson "DHT sensor library" PZEM004Tv30 PubSubClient
arduino-cli compile --fqbn esp32:esp32:esp32 init_node
arduino-cli upload --fqbn esp32:esp32:esp32 -p COM3 init_node
```

Ganti `COM3` dengan port ESP32 di komputermu.

## Pengaturan pertama

Nama Wi-Fi, password, alamat broker, dan API key tidak ditulis di kode. Semuanya diisi lewat Serial Monitor (115200 baud, akhir baris *Newline*) dan disimpan di memori NVS ESP32.

```
node INIT-NODE-01
key API_KEY_NODE
broker ALAMAT_BROKER 8883
wifi NAMA_WIFI|PASSWORD_WIFI
reboot
```

| Perintah | Guna |
|---|---|
| `show` | Menampilkan kondisi sensor, jaringan, MicroSD, dan batas alarm |
| `node ID` | Mengisi node ID |
| `key APIKEY` | Mengisi API key dari server |
| `broker ALAMAT [PORT]` | Mengisi alamat broker, port bawaan 8883 |
| `wifi SSID\|PASSWORD` | Mengisi Wi-Fi 2,4 GHz |
| `reboot` | Menyalakan ulang agar pengaturan dipakai |

NVS tidak dienkripsi, sehingga API key bisa dibaca oleh orang yang memegang board.

## Cara kerja

| Inti | Tugas |
|---|---|
| Inti 1 | Membaca sensor, memeriksa batas, menampilkan OLED, menerima perintah Serial |
| Inti 0 | Wi-Fi, MQTT, dan antrean data |

- **Alarm lokal** tetap bekerja tanpa jaringan. Batasnya diatur dari server dan disimpan di NVS.
- **Listrik padam** dikenali saat PZEM-004T yang tadinya terbaca berhenti menjawab, atau saat tegangannya di bawah 10 V.
- **Jaringan putus:** data disimpan di MicroSD dan dihapus setelah server membalas `batch_ack`. Tanpa kartu, 600 data terakhir (sekitar 30 menit) disimpan di RAM.
- **Waktu** diambil dari NTP. Data yang diukur sebelum jam sinkron diisi waktunya kemudian.

Batas awal sebelum ada pengaturan dari server:

| Besaran | Batas |
|---|---|
| Suhu inlet | maksimum 27 °C |
| Kelembapan | 20 sampai 80% |
| Tegangan | 205 sampai 240 V |
| Laju kenaikan suhu | 0,8 °C per menit |

## MQTT

Sambungan memakai TLS-PSK di port 8883. Identitas PSK adalah node ID, dan kuncinya SHA-256 dari API key. Login MQTT memakai node ID dan API key.

| Topik | Arah | Isi |
|---|---|---|
| `init/nodes/{node_id}/telemetry` | node ke server | Satu hasil ukur |
| `init/nodes/{node_id}/batch` | node ke server | Data dari antrean |
| `init/nodes/{node_id}/online` | node ke server | `online` atau `offline` (*Last Will*) |
| `init/nodes/{node_id}/status` | server ke node | Status untuk OLED |
| `init/nodes/{node_id}/command` | server ke node | `batch_ack` dan pengaturan node |

Contoh isi `telemetry` (nilai hanya ilustrasi):

```json
{
  "node_id": "INIT-NODE-01",
  "timestamp_utc": "2026-12-22T09:14:36.000Z",
  "is_buffered_data": false,
  "batch_seq_id": 1200,
  "device_health": {
    "power_source_mode": "AC_MAINS",
    "network_link_type": "WIFI",
    "wifi_rssi_dbm": -55,
    "pending_queue_files": 0,
    "config_rev": 1
  },
  "edge_anomaly_flag": false,
  "edge_alarm": null,
  "rack_thermal": {
    "temp_inlet_c": 26.1,
    "temp_outlet_c": 25.8,
    "humidity_inlet_rh": 51.0,
    "dew_point_c": 15.1,
    "thermal_roc_c_min": 0.0
  },
  "pre_ups_power": {
    "ac_voltage_rms": 232.3,
    "ac_current_rms": 0.88,
    "active_power_w": 164.0,
    "apparent_power_va": 204.4,
    "power_factor": 0.8,
    "ac_frequency_hz": 50.0,
    "energy_total_kwh": 1.2,
    "voltage_roc_v_s": 0.0,
    "sensor_status": "OK"
  }
}
```

## Batasan

- Akurasi DHT22 dan PZEM-004T belum dibandingkan dengan alat ukur acuan.
- Kabel PZEM-004T yang lepas saat node berjalan terbaca sebagai listrik padam.
