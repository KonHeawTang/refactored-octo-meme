# Smart Cold-Box

ESP32-S3 firmware สำหรับติดตามสภาพกล่องขนส่งสินค้า

```text
Sensor Nodes → ESP-NOW → Gateway → MQTT/TLS → ThingsBoard
```

- `node/` อ่าน DS18B20, DHT, MQ-135 และ LDR พร้อมควบคุมพัดลมของกล่อง
- `gateway/` รับข้อมูลหลาย Node, อ่าน DHT/MPU-6050 และส่งข้อมูลขึ้น ThingsBoard
- `shared/protocol.h` กำหนดรูปแบบข้อมูล, ACK และ CRC ให้ทั้งสองฝั่งใช้ตรงกัน
- `platformio.ini` เลือก build Node หรือ Gateway จาก root repo

## ใช้งาน

1. เปิด repo นี้ใน VS Code + PlatformIO
2. คัดลอก `config.example.h` เป็น `config.h` ใน `node/include/` และ `gateway/include/`
3. ตั้ง GPIO, Node ID, Gateway MAC และการเชื่อมต่อ Wi-Fi/ThingsBoard ให้ตรงกับของจริง
4. เลือก environment `node` หรือ `gateway` แล้ว Build / Upload

```powershell
pio run -e node
pio run -e gateway
```

ใช้ `node-native-usb` / `gateway-native-usb` หากบอร์ดใช้ native USB CDC
ไฟล์ `config.h` เป็นค่าของเครื่องนี้และไม่ขึ้น Git; แชร์เฉพาะ `config.example.h`

ยังเป็นต้นแบบ: ใช้ RAM buffer, ESP-NOW ยังไม่เข้ารหัส และผล risk เป็นกฎทดสอบ ยังไม่มี Random Forest บน MCU
