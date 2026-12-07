# Smart Cold-Box

ระบบติดตามสภาพกล่องขนส่งสินค้าด้วย ESP32-S3 เชื่อมต่อ ThingsBoard พร้อมประเมินความเสี่ยงบน Gateway และควบคุมพัดลมที่แต่ละกล่อง แม้อินเทอร์เน็ตขัดข้อง

```text
Sensor Nodes + Fans ── ESP-NOW ── Gateway ── MQTT over TLS ── ThingsBoard
```

## ภาพรวมระบบ

| อุปกรณ์ | เซนเซอร์ | หน้าที่ |
|---|---|---|
| Sensor Node ประจำกล่อง | DS18B20, DHT11, MQ-135, LDR | อ่านข้อมูล ตรวจฝาด้วย interrupt และควบคุมพัดลมภายในกล่อง |
| Gateway ประจำรถ | DHT11, MPU-6050 | รับข้อมูลหลาย Node, รัน Random Forest และส่งข้อมูลขึ้น Cloud |

ต้นแบบใช้ 2 Nodes และ 1 Gateway รองรับ registry สูงสุด 16 Nodes โดยค้นหา Node ID อัตโนมัติ **AI ทั้งสองโมเดลรันบน Gateway เท่านั้น**

## เริ่มใช้งาน

ใช้ VS Code พร้อม PlatformIO และเปิดโฟลเดอร์ root ของ repository

### 1. ตั้งค่าอุปกรณ์

สำหรับการตั้งค่าครั้งแรก คัดลอกไฟล์ตัวอย่างเป็น `config.h` หากมีไฟล์ตั้งค่าเดิมอยู่แล้ว ให้แก้ไฟล์เดิม

```powershell
Copy-Item node/include/config.example.h node/include/config.h
Copy-Item gateway/include/config.example.h gateway/include/config.h
```

| ฝั่ง | ค่าที่ต้องกำหนด |
|---|---|
| Node | `NODE_ID` ไม่ซ้ำกัน, `GATEWAY_MAC` เป็น STA MAC ของ Gateway และ GPIO ตามวงจร |
| Gateway | `PROJECT_ID`, Wi-Fi, `TB_MQTT_HOST`, `TB_MQTT_PORT`, `TB_ACCESS_TOKEN` และ `TB_CA_PEM` |
| ทุกบอร์ด | `PROJECT_TAG` ตรงกัน และใช้ protocol เวอร์ชันเดียวกัน |

- ใช้ Wi-Fi 2.4 GHz บน channel 1–11; Node ค้นหา channel ของ Gateway อัตโนมัติ
- ใช้เซนเซอร์จริง: ตั้ง `SIMULATED_SENSORS=0` ที่ Node และ `SIMULATED_VEHICLE_SENSORS=0` ที่ Gateway
- ใช้รีเลย์จริง: ตั้ง `FAN_OUTPUT_ENABLED=1` และ `FAN_ACTIVE_LEVEL` ให้ตรงกับโมดูล
- เก็บ credentials ใน `config.h` ซึ่งถูก Git ignore; แชร์เฉพาะไฟล์ตัวอย่าง ไม่ใส่ private key ของเซิร์ฟเวอร์ในบอร์ด

### 2. Build และ Upload

```powershell
pio run -e node
pio run -e gateway
```

ต่อบอร์ดที่ต้องการ Upload แล้วเลือก role ให้ตรงกัน:

```powershell
pio run -e node -t upload
pio run -e gateway -t upload
pio device monitor -b 115200
```

หากต่อหลายบอร์ด ให้ระบุ `--upload-port COMx` ตอน Upload และ `-p COMx` ตอนเปิด Monitor ส่วน environment `node-native-usb` / `gateway-native-usb` ใช้สำหรับบอร์ดที่ต้องการ native USB CDC

### 3. ตั้งค่า ThingsBoard

ใช้ credentials ของ Gateway เชื่อมต่อ MQTT/TLS; Node ไม่ต้องเชื่อม Cloud โดยตรง Gateway สร้าง child devices ชื่อ `coldbox-<PROJECT_ID>-node-<NODE_ID>` ผ่าน Gateway API

นำเข้า [tp.json](tp.json) ที่หน้า Dashboards แล้วตรวจ datasource และ entity aliases ให้ตรงกับอุปกรณ์ Gateway แสดงคงที่ ส่วนรายละเอียด Node เปลี่ยนเมื่อคลิกแถวในตาราง ตั้งค่าการแจ้งเตือนและ SMTP ที่ ThingsBoard ฝั่งเซิร์ฟเวอร์

## พฤติกรรมการทำงาน

### การควบคุมพัดลม

ค่าเริ่มต้นสำหรับทดลองที่อุณหภูมิห้อง ปรับได้ใน `node/include/config.h`:

| เงื่อนไข | คำสั่ง |
|---|---|
| DS18B20 ≥ 30°C ต่อเนื่อง 3 วินาที | เปิดพัดลม |
| DS18B20 ≤ 25°C | ปิดพัดลม |
| อุณหภูมิอยู่ระหว่างสองเกณฑ์ | คงสถานะเดิม |
| ยืนยันฝาเปิด, DS18B20 อ่านไม่ได้ หรือข้อมูลเก่าเกิน 3 วินาที | ปิดพัดลม |

Node ตัดสินใจเองโดยไม่รอ Gateway หรือ AI พัดลมใช้หมุนเวียนอากาศร่วมกับแหล่งความเย็น ไม่ได้สร้างความเย็นเอง เกณฑ์ต้องปรับตามสินค้าที่ทดลอง

### การส่งข้อมูลและทำงาน Offline

- ส่ง telemetry ประมาณ 1 Hz ใช้ CRC16, `boot_id` และ `seq` ตรวจความถูกต้องและข้อมูลซ้ำ
- Node รอ ACK 500 ms ส่งซ้ำสูงสุด 4 attempts ต่อรอบ ก่อนพัก 5 วินาที; ACK หมายถึง Gateway รับไว้แล้ว ไม่ใช่ Cloud บันทึกแล้ว
- Gateway เก็บได้ 64 samples ต่อ Node และตอบ `ACK_BUSY` เมื่อเต็ม ส่วน Node เก็บได้ 16 samples และทิ้งเก่าสุดเมื่อเต็ม พร้อมรายงานจำนวนที่สูญหาย
- Cloud ใช้ MQTT QoS 1 รอ PUBACK ก่อนนำข้อมูลออกจากคิว และส่งย้อนหลังพร้อม timestamp ที่ประมาณจากเวลาของ Node และ UTC ของ Gateway
- TLS ตรวจ CA และ hostname และรอ SNTP ก่อนเชื่อมต่อ ปัญหา Cloud ไม่หยุดการอ่านเซนเซอร์และการควบคุมภายในกล่อง

### AI บน Gateway

| โมเดล | ข้อมูลเข้า | ผลลัพธ์ |
|---|---|---|
| Box risk · 25 trees | อุณหภูมิ, RH, gas ratio, แนวโน้มอุณหภูมิ และข้อมูลฝา รวม 8 features | ปกติ / เฝ้าระวัง / เสี่ยงสูง |
| Motion · 20 trees | สถิติความเร่งและ gyro รวม 7 features จาก MPU 50 Hz | นิ่ง / เคลื่อนไหว / กระแทกแรง |

โมเดลกล่องรอ baseline ก๊าซประมาณ 60 วินาทีต่อ Node ก่อนเริ่มประเมิน การรอนี้ไม่ใช่การอุ่น heater ของ MQ-135 ส่วนโมเดล motion ใช้หน้าต่าง 25 samples และประเมินทุก 10 samples ข้อมูลไม่พร้อมแสดง `Unavailable`

ไฟล์โมเดลมาจาก commit `786d927` และตรวจสอบ SHA-256 ได้จาก [model_manifest.json](AI/model_manifest.json) ผลที่ระบุในรายงานคือ accuracy 98% สำหรับกล่อง และ 96% สำหรับ motion บนการแบ่งข้อมูลตามเวลา 80/20; ยังไม่ใช่ผลยืนยันบนรอบทดลองใหม่หรือความตรงกันระหว่าง PC กับ ESP32

## FreeRTOS

| บอร์ด | Core 0 | Core 1 |
|---|---|---|
| Node | CommunicationTask (priority 2), LogTask (1) | LidControlTask (3), SensorTask (1) |
| Gateway | NodeDataTask (3), CloudTask (1) | MpuSampleTask (2), VehicleSensorTask (1), AITask (1) |

ใช้ Queue ส่งข้อมูลระหว่าง tasks และ mutex เฉพาะช่วงอัปเดตข้อมูลร่วม LDR ISR ส่ง event ให้ task ทำ debounce 50 ms; ไม่มี Serial, AI หรือ network ภายใน ISR

## จุดอ้างอิง Embedded Engineering

โค้ดกำกับแต่ละส่วนด้วยคอมเมนต์ `[E1 RTOS]`, `[E2 Interrupt]`, `[E4 Reliable communication]`, `[E5 Security]` และ `[E7 On-device AI]`

| เกณฑ์ | Implementation | จุดอ้างอิงในโค้ด |
|---|---|---|
| **E1 · FreeRTOS** | Node 4 tasks / Gateway 5 tasks แยก core, priority และ stack; สื่อสารผ่าน Queue และ mutex | [Node queues](node/src/main.cpp#L90), [Node tasks](node/src/main.cpp#L473), [Gateway tasks](gateway/src/main.cpp#L839), [task/stack helpers](shared/rtos_tasks.h#L6) |
| **E2 · Interrupt** | LDR CHANGE ISR → Queue → deferred debounce → นับครั้ง/เวลาเปิดฝาและสั่งพัดลม OFF | [ISR](node/src/main.cpp#L130), [processLid](node/src/main.cpp#L160), [attachInterrupt](node/src/main.cpp#L463), [lid state machine](shared/lid_state.h#L4) |
| **E4 · Reliable communication** | CRC, boot/seq, ACK/BUSY, retry, dedup และ RAM store-and-forward; MQTT QoS 1 รอ PUBACK | [Node ACK/retry](node/src/main.cpp#L345), [Gateway receive/ACK](gateway/src/main.cpp#L224), [cloud publish](gateway/src/main.cpp#L456), [protocol](shared/protocol.h#L17), [queues/dedup/timestamps](shared/delivery.h#L5) |
| **E5 · Security** | ตรวจ cloud config และ CA PEM, รอ SNTP, ตรวจ CA/hostname ผ่าน TLS; credentials ไม่อยู่ใน Git และมี secret scanning | [config policy](shared/cloud_security.h#L5), [CA parsing](gateway/src/main.cpp#L132), [config validation](gateway/src/main.cpp#L792), [TLS setup](gateway/src/main.cpp#L830), [secret scan](.github/workflows/secret-scan.yml) |
| **E7 · On-device AI** | Random Forest สองตัวรันใน Gateway AITask: box risk และ motion/shock พร้อม feature windows แยกจากงานเครือข่าย | [box inference](gateway/src/main.cpp#L143), [MPU windows](gateway/src/main.cpp#L360), [motion inference](gateway/src/main.cpp#L421), [feature processing](gateway/include/ai_features.h), [model manifest](AI/model_manifest.json) |

ไฟล์โมเดลที่ใช้จริง: [coldbox_rf_model.h](gateway/include/coldbox_rf_model.h) และ [gateway_shock_model.h](gateway/include/gateway_shock_model.h) ส่วน E3, E6 และ E8 ไม่ได้เลือกทำ


## โครงสร้าง Repository

```text
node/           เฟิร์มแวร์ Sensor Node และ config ตัวอย่าง
gateway/        เฟิร์มแวร์ Gateway และโมเดลที่ฝังบน MCU
shared/         Protocol, delivery, fan/lid state และ TLS policy
AI/             สคริปต์ฝึกโมเดลและ artifact manifest
tests/          Host tests สำหรับ state machines, protocol และ AI features
tools/          เครื่องมือตรวจ MQTT/TLS
tp.json         ThingsBoard dashboard
platformio.ini  Build environments จาก root repository
```