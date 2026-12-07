# Smart Cold-Box

ESP32-S3 firmware สำหรับติดตามสภาพกล่องขนส่งสินค้า

```text
Sensor Nodes → ESP-NOW → Gateway → MQTT/TLS → ThingsBoard
```

- `node/` อ่าน DS18B20, DHT, MQ-135 และ LDR พร้อมควบคุมพัดลมของกล่อง
- `gateway/` รับข้อมูลหลาย Node, อ่าน DHT/MPU-6050 และส่งข้อมูลขึ้น ThingsBoard
- `shared/protocol.h` กำหนดรูปแบบข้อมูล, ACK และ CRC ให้ทั้งสองฝั่งใช้ตรงกัน
- `platformio.ini` เลือก build Node หรือ Gateway จาก root repo
- `AI/` สคริปต์ฝึก Random Forest 2 ตัว และ `model_manifest.json` (SHA-256 ของไฟล์โมเดลที่ฝังใน Gateway)
- `tests/` host tests (CRC, dedup, state machine, config, features) และ `tools/` ตัวตรวจ TLS ที่ไม่ publish telemetry
- `tp.json` Dashboard ของ ThingsBoard นำเข้าผ่านหน้า Dashboards; การแจ้งเตือนอีเมลตั้งใน ThingsBoard Notification center และส่งผ่าน Resend (SMTP) ที่ฝั่งเซิร์ฟเวอร์ ไม่เก็บ credential ใน repo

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

ยังเป็นต้นแบบ: ใช้ RAM buffer และ ESP-NOW ยังไม่เข้ารหัส Gateway รวม RF กล่องและ motion ของเพื่อนแล้ว แต่ยังต้องตรวจ PC/ESP32 parity และทดสอบกับข้อมูลใหม่ ผลนี้ยังไม่ใช่การรับรองความสดสินค้า

## หลักฐาน Embedded Depth (E1, E2, E4, E5, E7)

โค้ดแต่ละส่วนมี comment ภาษาอังกฤษกำกับก่อนบล็อก เช่น `// [E2 Interrupt]` ค้นได้ด้วย `grep -rn "// \[E" node gateway shared` เลขบรรทัดอ้างอิงตามไฟล์ใน commit ที่ส่งงาน

| ข้อ | สิ่งที่ทำ | ตำแหน่งในโค้ด |
|---|---|---|
| E1 RTOS | Node 4 tasks, Gateway 5 tasks, กำหนด core/priority/stack, สื่อสารผ่าน Queue และ mutex, log stack ทุก 30 s | `node/src/main.cpp` 90, 211–246, 248–293, 295–309, 396–411, 423–431, 473–477; `gateway/src/main.cpp` 110, 360–419, 572–668, 670–680, 682–707, 723–778, 784–788, 839–845; `shared/rtos_tasks.h` |
| E2 Interrupt | ISR ของ LDR (GPIO CHANGE) ส่ง event เข้า Queue, LidControlTask debounce, นับครั้งและเวลาเปิดฝา, สั่งพัดลม OFF | `node/src/main.cpp` 130–143 (ISR), 160–186 (debounce), 248–293, 463–471 (attachInterrupt); `shared/lid_state.h` 4–50 |
| E4 Reliable communication | CRC16 + bootId/seq, ACK/BUSY, retry สูงสุด 4 ครั้ง, ring buffer Node 16 samples, dedup และ queue 64 samples/Node ที่ Gateway, ส่ง MQTT QoS 1 แล้วลบเมื่อได้ PUBACK | `shared/protocol.h` 17–69; `shared/delivery.h` 5–86; `node/src/main.cpp` 197–209, 321–343, 345–394; `gateway/src/main.cpp` 224–294, 456–468, 615–663 |
| E5 Security | MQTT over TLS ตรวจ CA และ hostname, ไม่มี insecure/plaintext fallback, รอ SNTP ก่อน TLS, ตรวจ config และ parse CA PEM, credential อยู่ใน `config.h` ที่ git ignore, Gitleaks ใน CI | `gateway/src/main.cpp` 132–141, 580–614, 792–800, 830–838; `shared/cloud_security.h` 5–67; `gateway/include/settings.h`; `.gitignore`; `.github/workflows/secret-scan.yml` |
| E7 On-device AI | Random Forest 2 ตัวรันบน ESP32-S3 ของ Gateway: ความเสี่ยงสินค้าต่อกล่อง (8 features) และ motion/shock จาก MPU-6050 (7 features) | `gateway/src/main.cpp` 143–155, 340–419, 421–449, 723–778; `gateway/include/ai_features.h` 11–123; `gateway/include/coldbox_rf_model.h`, `gateway_shock_model.h`; `AI/` |

E3, E6 และ E8 ไม่ได้เลือกทำ

## FreeRTOS / E1

AI อยู่เฉพาะ Gateway; Node ควบคุมพัดลมด้วยกฎจาก DS18B20 และฝาโดยตรง

| บอร์ด | Task | Core | Priority | Stack (bytes) | หน้าที่ |
|---|---|---:|---:|---:|---|
| Node | CommunicationTask | 0 | 2 | 4096 | ส่ง ESP-NOW, ACK/retry, channel scan และ ring buffer |
| Node | LogTask | 0 | 1 | 4096 | Serial และสถิติ stack |
| Node | LidControlTask | 1 | 3 | 4096 | รับ LDR events, debounce, คุมพัดลมทุก 10 ms, สร้าง telemetry ทุก 1 s |
| Node | SensorTask | 1 | 1 | 4096 | DS18B20/MQ/LDR ทุกประมาณ 1 s; DHT อ่านใหม่เมื่อครบอย่างน้อย 2.2 s |
| Gateway | NodeDataTask | 0 | 3 | 4096 | ตรวจ packet, dedup, เก็บ sample และตอบ ACK ก่อนส่งงาน AI |
| Gateway | CloudTask | 0 | 1 | 8192 | MQTT/TLS/reconnect; ไม่ถือ state mutex ระหว่างรอเครือข่าย |
| Gateway | MpuSampleTask | 1 | 2 | 4096 | MPU 50 Hz และ feature window ส่ง Queue ไป AITask |
| Gateway | VehicleSensorTask | 1 | 1 | 4096 | DHT11 ทุก 2.2 s และ vehicle snapshot ทุก 1 s |
| Gateway | AITask | 1 | 1 | 8192 | รับ sample จาก Queue และ inference นอก state mutex |

Priority ตัวเลขสูงทำงานก่อนเมื่อพร้อมรัน การแบ่ง core เป็นของ tasks แอป ไม่ได้ย้าย system tasks ของ Wi-Fi/FreeRTOS ทั้งหมด การอ่าน sensor และ AI ยังคงเป็นคนละ task แม้อยู่ core เดียวกัน

Node data flow: SensorTask → latest-value Queue (1) → LidControlTask → outgoing Queue (4) → CommunicationTask → ring buffer (16) → ESP-NOW; LDR ISR → event Queue (8) → LidControlTask. ACK callback → ACK Queue (8) → CommunicationTask. Status/report ใช้ latest-value Queue ขนาด 1; LogTask ช้าไม่ขวางการควบคุม ข้อมูลรายงานที่ยังไม่ได้แสดงอาจถูกแทนที่ ส่วน outgoing Queue เต็มจะเพิ่ม Dropped

Gateway data flow: ESP-NOW callback → RX Queue (32) → NodeDataTask → ACK + AI Queue (32) → AITask. Pending samples แยกต่อ Node (64) และ vehicle snapshot ใช้ state mutex เฉพาะช่วงสั้น; ไม่มี network/sensor I/O หรือ inference ใน mutex. AI Queue เต็มยัง ACK ข้อมูลที่รับเก็บแล้ว โดย sample นั้นมี risk unavailable; ไม่รายงานเป็นปกติ ผล AI ผูกกับ boot/seq ของ sample และไม่เขียนทับผลล่าสุดจากคนละ sample

### กฎพัดลมสำหรับ prototype อุณหภูมิห้อง

ปรับได้ใน node/include/config.h: FAN_T_ON_C=30.0f, FAN_T_OFF_C=25.0f, FAN_HOLD_MS=3000u, SENSOR_STALE_MS=3000u หาก config เดิมไม่มีจะใช้ค่าเริ่มต้นนี้ เปิดเมื่อ DS18B20 ≥30°C ต่อเนื่อง 3 s; ปิดเมื่อ ≤25°C; ช่วงกลางคงสถานะ ฝาเปิด/DS invalid/ข้อมูล sensor เก่าเกิน 3 s สั่ง OFF โดยไม่รอ Gateway. ไม่ใช่เกณฑ์รักษาความเย็นสินค้า และ FAN_OUTPUT_ENABLED ต้องตรงกับการทดลองจริง

### สาธิต E1 หลัง Upload

1. ใช้ branch train-model ตรวจ Node ID/MAC และ config ของแต่ละบอร์ด ก่อน Upload; Gateway ตั้ง VEHICLE_DHT_MODEL เป็น DHT11 และเลือก SIMULATED_VEHICLE_SENSORS ตามที่ต้องการ ไม่ได้เปลี่ยน secrets/config ส่วนตัวให้อัตโนมัติ
2. เก็บ boot log `[RTOS]` ให้เห็น core/priority/stack; ทุก 30 s มี min_free_stack เป็น bytes ค่าเริ่มต้น stack ยังต้องปรับจากผลรันจริง
3. เปิด 2 Nodes + Gateway พร้อมกัน ปิดอินเทอร์เน็ตโดยคง AP ไว้: Node ต้องอ่าน/คุมฝาต่อ และ Gateway ต้องรับ/ตอบ ACK ขณะ Cloud reconnect (หากปิด AP ด้วยจะเป็นอีกกรณีเรื่อง channel/re-discovery)
4. เปิดฝาระหว่าง DS conversion/Cloud reconnect: พัดลมต้องสั่ง OFF หลัง debounce โดยไม่รอ sensor read หรือ AI เปรียบเทียบเหตุการณ์จริงกับ Serial/วิดีโอ ความหน่วงจริงยังต้องวัดบนบอร์ด
5. ทดสอบ DS หลุด/ข้อมูลค้างให้พัดลม OFF ตรวจ stack ไม่ใกล้หมด ไม่มี watchdog/reset และเก็บ log ต่อเนื่อง ไม่อ้างว่า hardware ผ่านจาก compile อย่างเดียว

E1 มี implementation แล้ว แต่ยังต้องเก็บหลักฐานทดสอบบอร์ดจริง ส่วน E2/E4/E5/E7 ยังมีรายการตรวจและแก้แยกต่างหาก

## LDR interrupt / E2

นำวิธี masked interrupt/deferred debounce จาก collector ที่ใช้งานได้มาใช้กับ Node ระบบหลัก โดยไม่แก้ collector และไม่ใช้ ADC polling ค้นหาการเปิดฝา

`GPIO6 CHANGE → ISR mask ขา + Queue → LidControlTask ตรวจจนระดับนิ่ง 50 ms → ยืนยันสถานะ/นับครั้ง/เวลา → rearm IRQ`

- ISR ไม่มี Serial, ADC, sensor I/O, AI หรือ network และไม่นับทุกขอบที่เด้งเป็นการเปิดฝา
- ขณะไม่มี IRQ pending ไม่อ่าน GPIO เพื่อค้นหาสถานะใหม่; การอ่าน GPIO ระหว่าง debounce และช่วง read/rearm race เป็น deferred processing ของ IRQ เดิม
- ขา GPIO18 เป็น raw ADC เพื่อวินิจฉัยเท่านั้น ไม่ได้ใช้ตัดสินฝา; LID_OPEN_LEVEL ปรับตามการต่อวงจร
- เปิดนานน้อยกว่า LID_DEBOUNCE_MS อาจไม่ถูกนับ ค่าเริ่มต้น 50 ms ปรับได้ใน node/include/config.h
- IRQ ถูก mask ระหว่าง burst จึงแสดง IRQ bursts ไม่ใช่จำนวนทุกขอบสัญญาณจริง หาก Queue เต็มจะเพิ่ม dropped และ Task กู้การตรวจ/เปิด IRQ กลับ ไม่ปล่อยให้ขาค้างถูก mask
- เปิดฝาตอนบูต: Opened count เริ่ม 0 ไม่สร้าง event เปิดขึ้นเอง แต่ Open total เริ่มสะสมเวลาที่สังเกตว่าฝาเปิดตั้งแต่เริ่มเฝ้าดู การเปิดที่ยืนยันแต่ละครั้งหลังเริ่มต้นจึงค่อยเพิ่ม count
- Count/เวลารีเซ็ตเมื่อ Node reboot; เวลานับจากจุดยืนยันหลัง debounce ไม่ใช่การวัดขอบไฟฟ้าด้วย logic analyzer
- สถานะฝาใช้กฎเดิม: เมื่อยืนยัน OPEN สั่งพัดลม OFF; AI ไม่เกี่ยวข้องกับการตัดสินนี้

สาธิต E2: ปิดฝานิ่ง 2 นาทีแล้ว count ต้องไม่เพิ่ม → เปิดค้างอย่างน้อย 1 s และปิด ทำ 5 รอบ เทียบ count เพิ่ม 5 กับเวลาในวิดีโอ → ทดสอบบูตขณะเปิด (count 0) → ดู IRQ dropped ต้องเป็น 0 ในสภาพปกติ → ทำซ้ำระหว่าง Cloud reconnect และทดสอบปิดฝาในแสงภายนอกหลายระดับ หากระดับ GPIO ไม่ข้าม logic threshold ต้องแก้วงจร/ตำแหน่งรับแสง ไม่ใช่ลด debounce เพื่อกลบปัญหา

Host tests ตรวจ state machine เท่านั้น ไม่ได้พิสูจน์ ISR/registers/ระดับแรงดันจริง ต้อง Upload และเก็บ log บนบอร์ดก่อนสรุป E2 ผ่านการสาธิต

## Reliable delivery / E4 (protocol v2)

ต้อง Upload Node และ Gateway พร้อมกัน: v2 ใช้ Telemetry 48 bytes และ ACK 20 bytes ฝั่งเก่า v1 จะถูกปฏิเสธอย่างชัดเจน ไม่ใช่เงียบ ๆ อ่าน struct ผิด ห้ามอ้างว่าผ่านการสาธิตจาก host tests/build เพียงอย่างเดียว

### ACK และ buffer

- Node ใช้ seq เดิมและ sample snapshot เดิมเมื่อ retry; สำเนาส่งอัปเดต sentUptimeMs, nodeDropped และ CRC ทุกครั้ง รอ ACK 500 ms สูงสุด 4 attempts ต่อรอบก่อนพัก 5 s การค้นหา channel อาจเริ่มรอบส่งใหม่เมื่อเปลี่ยน channel
- ACK_ACCEPTED หมายถึง Gateway รับไว้ใน RAM หรือเป็น sample ซ้ำที่เคยรับแล้ว ไม่ได้หมายถึง Cloud เก็บแล้ว; ACK_BUSY หมายถึงยังไม่รับ Node ต้องคงหัวคิวและรอ 1 s ไม่สแกน channel เพียงเพราะ buffer เต็ม
- Gateway คิวข้อมูล 64 samples ต่อ Node สูงสุด registry 16 Node; คิวเต็มไม่ทิ้งข้อมูลที่เคย ACK แล้ว แต่ตอบ BUSY retry ของ sample ล่าสุดที่เคยรับยัง ACK ได้แม้คิวเต็ม ส่วน seq ที่เก่ากว่านั้นจะไม่ถูกเพิ่มคิวและไม่ ACK ว่ารับแล้วหากยืนยันไม่ได้
- Node ยังมี buffer 16 samples และ outgoing Queue 4; เกินความจุ Node ทิ้งเก่าสุดที่ยังไม่ ACK พร้อมเพิ่ม Dropped และส่ง node_dropped_total ขึ้น Cloud จึงไม่มีการรับประกัน zero loss เมื่อขาดเน็ตนานไม่จำกัด ที่ 1 Hz คิว Gateway ว่างเริ่มต้นรองรับประมาณ 64 s ต่อ Node ก่อน backpressure โดยความจุจริงขึ้นกับ backlog เดิม
- Gateway dedup ด้วย node/MAC + boot/seq และจำ boot เก่า 4 รอบเพื่อกัน packet เก่าย้อนกลับมาทับสถานะ boot ล่าสุด ไม่ใช่การป้องกัน replay ทาง cryptography
- Gateway เก็บสภาพรถย้อนหลังอีก 64 samples ที่ประมาณ 1 Hz เต็มแล้วปฏิเสธ sample รถใหม่และเพิ่ม vehicle_dropped; shock count ล่าสุดยังคงอยู่ในสถานะรถ
- ทุกคิวเป็น RAM ไฟดับ/รีเซ็ต Gateway ข้อมูลที่ยังไม่ถึง broker หาย ไม่มี SD/flash journal และหลัง Gateway reboot ประวัติ dedup เดิมหาย

### MQTT และเวลา

ใช้ 256dpi/MQTT 2.5.2 บน WiFiClientSecure เดิม ส่ง QoS 1 แบบรอ matching broker PUBACK แล้วจึงลบหัวคิว หากล้มเหลวยังคง sample ไว้และ reconnect ทุกงานนี้อยู่ CloudTask core 0 priority ต่ำ ไม่ถือ mutex ระหว่างรอเครือข่าย

Node ไม่ได้มี RTC/NTP ของตัวเอง: Gateway ประมาณเวลาสร้าง snapshot ด้วย `received_gateway_monotonic_ms − uint32(sentUptimeMs − uptimeMs)` แล้วแปลงผ่าน UTC anchor หลัง NTP พร้อม `timestamp_estimated=true` อายุจาก Node รวมเวลารอคิว/retry และรองรับ uptime wrap ภายในช่วงอายุ packet ที่ยอมรับ 24 h มีความคลาดเคลื่อนจาก ESP-NOW latency/NTP/clock drift จึงไม่ใช่ UTC ที่สอบเทียบจาก Node

ถ้า Gateway ยังไม่ได้ sync NTP จะเก็บ monotonic timestamps ไว้และยังไม่ส่ง TLS เมื่อ sync แล้วค่อยคำนวณ ts รวม sample ที่เกิดก่อน Gateway boot ได้ Timestamp ของแต่ละ sample ถูกตรึงก่อนส่งครั้งแรก retry หลัง reconnect ใช้ ts เดิม

Sample payload ใช้ Gateway API `{device:[{ts:unix_ms,values:{...}}]}`; สถานะ online/backlog ส่งแยกด้วยเวลาปัจจุบัน ไม่เอาสถานะปัจจุบันไปปนเวลาเก็บข้อมูลย้อนหลัง และผล AI ถูกผูกกับ boot/seq ของ sample เดิม รอ AI สูงสุด 500 ms ก่อนอนุญาตส่ง unavailable

QoS 1 เป็น at-least-once ถึง broker: หาก PUBACK หาย อาจส่งซ้ำได้ ไม่ใช่ exactly-once และไม่ใช่ใบรับรองว่า ThingsBoard rule chain/database/dashboard ประมวลผลเสร็จแล้ว ต้องตรวจข้อมูลปลายทางจริงด้วย boot_id/seq/ts

### สาธิต E4

1. ใช้ 2 Node IDs ต่างกันและ protocol v2 ทั้งหมด เก็บ seq/boot_id/ts จาก ThingsBoard ก่อนทดสอบ
2. ปิดเฉพาะทางออก Internet 30 s โดยคง AP/Wi-Fi ไว้: Sensor/พัดลม/ACK ต้องทำงานต่อ cloud_backlog เพิ่ม แล้วเปิด Internet ตรวจ backlog ลดและ boot/seq ที่รับไว้ถูกส่งย้อนหลัง ts ต้องเป็นช่วงที่เกิดจริง ไม่ใช่เวลา reconnect ทั้งหมด
3. ปิด Gateway ชั่วคราวเพื่อสาธิต ACK timeout/retry และ Node buffer ต้องแยกจากการตัด Internet และไม่อ้างว่าข้อมูล RAM ที่ Gateway รับไว้ก่อนปิดจะรอดไฟดับ
4. ทดสอบเกินความจุ: Gateway หยุดรับใหม่ด้วย BUSY ไม่เอาข้อมูลหัวคิวที่ ACK แล้วออกเอง; Node ที่เต็มแสดง Dropped และตรวจ node_dropped_total หลังกลับมา
5. ตัดเครือข่ายขณะ publish/PUBACK: หัวคิวต้องคงเดิมจนยืนยันได้ อาจมี duplicate ถึง broker ตรวจด้วย identity ไม่ใช่นับจำนวนข้อความอย่างเดียว
6. บูต Node ใหม่ seq เริ่มใหม่แต่ boot_id ต้องเปลี่ยน ทดสอบ 2 Node พร้อมกัน ไม่ให้ state/AI/ข้อมูลย้อนหลังปนกัน

Host tests ตรวจ CRC, layouts, dedup, queue overflow/backpressure, simulated PUBACK confirmation และการคำนวณเวลา ไม่ได้แทนการทดสอบ broker/TLS/ThingsBoard จริง เก็บ screenshot/log ของแต่ละกรณีก่อนสรุป E4 ผ่าน

อ้างอิง: https://github.com/256dpi/arduino-mqtt/tree/v2.5.2 และ https://thingsboard.io/docs/reference/gateway-mqtt-api/

## Cloud security / E5

Gateway ใช้ MQTT บน WiFiClientSecure ตรวจ CA และ hostname ของ TB_MQTT_HOST โดย SDK ที่ติดตั้งเรียก mbedtls_ssl_set_hostname และ VERIFY_REQUIRED เมื่อใช้ setCACert ไม่มี setInsecure หรือ plaintext fallback ไม่ต้องใส่ private key ของเซิร์ฟเวอร์ลง ESP32

ก่อนเปิด Cloud ตรวจ PROJECT_ID (1–32 ตัวอักษรอังกฤษ/ตัวเลข/_/-), SSID/password, host, port, token (ASCII ไม่มีช่องว่าง 1–256 ตัว) และ PEM ที่ไม่ใช่ placeholder/private key จากนั้น parse X.509 ด้วย mbedTLS จริง หากไม่ผ่านปิดเฉพาะ Cloud และยังเริ่ม ESP-NOW/AI/เซนเซอร์ได้ การ parse ผ่านยังไม่ใช่การรับรอง trust/วันหมดอายุ/hostname ซึ่งตรวจตอน TLS handshake

รอ SNTP callback ยืนยันเวลาในการบูตรอบนี้ผ่าน EventGroup ก่อน TLS และก่อนสร้าง UTC anchor สำหรับส่งย้อนหลัง ไม่ใช้แค่ค่า time() ที่ดูเหมือนเป็นปีปัจจุบัน หาก NTP ไม่มาไม่ลดระดับความปลอดภัย Local tasks ยังทำงานและ buffer มีขีดจำกัดตาม E4 SNTP เองยังไม่ใช่แหล่งเวลาที่พิสูจน์ตัวตนด้วย cryptography

Log แสดงเฉพาะชื่อขั้นตอนและ error codes ไม่พิมพ์ SSID/password/token/PEM; MQTT token ผิดเป็นคนละกรณีกับ TLS certificate ผิด ทดสอบต้องใช้ token ที่มีรูปแบบถูกแต่ไม่ใช่ credential จริง ไม่ใช่ placeholder ที่โดน config validator บล็อกตั้งแต่ต้น

### Secrets

ใส่ค่าจริงใน gateway/include/config.h ที่ถูก ignore และแชร์เฉพาะ config.example.h ไฟล์ .env, secrets และ private-key/certificate files ถูก ignore มี Gitleaks workflow ตรวจประวัติ Git และ CI guard ตรวจไม่ให้ local config/key files ถูกติดตาม การ ignore ไม่ลบ secret ที่เคย commit: ถ้าเคยรั่วต้อง rotate ที่เซิร์ฟเวอร์และจัดการ Git history แยก ไม่ได้ทำ auto-rotation ให้

Credential ยังถูกฝังใน firmware ที่ flash ลงบอร์ด ไม่ใช่ encrypted secret vault และยังไม่ได้เปิด Secure Boot/Flash Encryption การผ่าน E5 transport security ไม่ได้แปลว่าระบบ production hardened ครบทุกด้าน

### เครื่องมือตรวจจาก Windows (ไม่ publish telemetry)

ใช้ Python มาตรฐาน ไม่ต้องติดตั้งแพ็กเกจเพิ่ม เปิด PowerShell ที่ root repo:

```powershell
py tools/check_cloud_tls.py --host mqtt-test.aimlxv.dev --port 8883 --ca "C:/path/to/fullchain.pem" --negative-tests
```

เครื่องมือให้กรอก token แบบซ่อนข้อความ หรืออ่านจาก environment TB_ACCESS_TOKEN หากตั้งไว้ ไม่รับ token ผ่าน command-line argument และไม่บันทึก token ลงไฟล์ รันในช่วงทดสอบที่ยอมให้ Gateway reconnect ได้ เผื่อเซิร์ฟเวอร์จำกัดจำนวน sessions ต่อ device

ผลที่ต้องเห็น: TLS/hostname ถูกต้องผ่าน → credential จริง CONNACK 0 → empty trust store ถูกปฏิเสธ → hostname ผิดถูกปฏิเสธด้วยเหตุ hostname → credential สุ่มผิด CONNACK 4/5 หาก TCP ล่ม/timeout/เซิร์ฟเวอร์ปิดโดยไม่มีเหตุผล จะรายงาน FAIL/INCONCLUSIVE ไม่อ้างว่าผ่านการปฏิเสธ auth แล้ว

### หลักฐานบนบอร์ดสำหรับ E5

1. Config จริง/CA ถูก: เห็น `[E5] SNTP confirmed` แล้ว `TB connected` และ telemetry ใน ThingsBoard
2. ใช้ CA PEM ที่ parse ได้แต่ไม่เกี่ยวกับเซิร์ฟเวอร์: ต้อง TLS ล้มเหลว ไม่มีการ connect แบบ insecure ตามมา อย่านับแค่ PEM ขาดเป็นหลักฐานทดสอบ peer verification
3. คืน CA ถูกแล้วใส่ token ทดสอบที่รูปแบบถูกแต่ credential ผิด: TLS ต้องไปถึง MQTT แล้ว CONNACK ปฏิเสธ ไม่มี publish สำเร็จ
4. ปิดการเข้าถึง NTP ก่อนบูต: ต้องเห็น Waiting for SNTP และไม่เริ่ม TLS; local sensing/fan/ESP-NOW ทำงานต่อ คำนึงถึง buffer จำกัดของ E4
5. คืนค่าจริง ทดสอบ reconnect เก็บ log เฉพาะ error/status ห้ามถ่าย secret ใน config/Terminal ลงหลักฐาน

Host tests/เครื่องมือ Windows ไม่ใช่หลักฐานว่า ESP32 ผ่านทุกกรณีจริง ต้อง Upload Gateway และทำรายการบนบอร์ดก่อนสรุป E5 สาธิตผ่าน


## Gateway AI / E7 — friend models on the current main architecture

ใช้โมเดลจริงจาก `train-model` commit `786d927` ทั้งสองไฟล์โดยไม่แก้ต้นไม้และไม่ฝึกใหม่ (`AI/model_manifest.json` บันทึก SHA-256) ชื่อ `node_model.py` หมายถึงโมเดลข้อมูลกล่อง ไม่ได้รัน AI บน Node; inference ทั้งสองตัวอยู่ใน Gateway AITask เท่านั้น สคริปต์ฝึกของเพื่อนถูกเก็บไว้ โดยเปลี่ยน display เป็น print เพื่อเปิดจาก Python ปกติได้ ยังต้องเตรียม datav2 และ dependencies เอง

| Core | Task | Priority | หน้าที่ |
|---|---|---|---|
| 0 | NodeDataTask / CloudTask | 3 / 1 | ESP-NOW + ACK/BUSY / verified TLS + QoS1 replay |
| 1 | MpuSampleTask | 2 | อ่าน MPU 50 Hz และสร้างหน้าต่าง 25 samples ส่ง Queue ทุก 10 samples |
| 1 | VehicleSensorTask / AITask | 1 / 1 | DHT11 + snapshot รถ 1 Hz / รัน RF ทั้งสองตัวโดยไม่ถือ mutex |

- Box RF: float 8 features ตามลำดับใน `AI/node_model.py`; เก็บ baseline ก๊าซคงที่จาก 60 วินาทีแรกที่ normalize เป็น 1 Hz ก่อนเริ่มทำนาย แยก history ต่อ Node/boot; mean 30 samples และ diff(30) ใช้ข้อมูลย้อนหลัง 31 samples ค่าขาดช่วงสั้นใช้ forward-fill สูงสุด 4 วินาที เกินนั้นเริ่ม warm-up ใหม่
- การรอ baseline นี้ไม่ใช่การอุ่น heater ของ MQ-135 ต้องให้เซนเซอร์เสถียรก่อนเริ่มรอบทดลอง อีกทั้ง Node ปัจจุบันส่ง gas snapshot 1 Hz ขณะที่ข้อมูลฝึกเฉลี่ย gas จาก collector 20 Hz จึงยังมีความต่างด้าน sampling ที่ต้องประเมินกับข้อมูลจริง
- Shock RF: float 7 features ตรงสูตรและหน่วยของเพื่อน; MPU +/-8 g (4096 LSB/g), gyro +/-500 dps (65.5 LSB/dps), DLPF/ODR ตรง collector หน้าต่างที่อ่านขาด ช้าเกิน 35 ms หรือถี่กว่า 10 ms จะเริ่มใหม่ ไม่เชื่อมข้อมูลคนละช่วงเข้าด้วยกัน
- ระหว่าง warm-up/เซนเซอร์เสีย/ผลหมดอายุ ส่ง risk หรือ motion เป็น null พร้อม source=rf_unavailable ไม่แทนด้วย Normal; กรองผล inference เก่าหลัง MPU reconnect และนับ Queue drops ได้
- Motion class: 0 Still / 1 Motion / 2 Shock; นับ shock_count เมื่อผล RF เปลี่ยนเข้า class 2, ไม่ใช่ตั้ง threshold g เพื่อจำแนกแทนโมเดล
- เพิ่ม vehicle_motion_class, vehicle_motion_valid, vehicle_peak_g, vehicle_shock_source, vehicle_shock_infer_us และ shock_ai_queue_dropped; peak คือค่าสูงสุดของหน้าต่างที่ประมวลผลตั้งแต่ snapshot ที่เข้าคิวได้ครั้งก่อน ไม่ใช่ค่า peak ของแต่ละกล่อง และอาจพลาดแรงสั้นกว่าการสุ่มตัวอย่าง
- Node firmware, protocol v2, local fan rules, E2 interrupt, E4 buffer/PUBACK และ E5 certificate verification ใช้ของ main ต่อไป

ผลประเมินในรายงาน (หัวข้อ 4.2): โมเดลกล่อง accuracy 98 % และโมเดล motion/shock 96 % บนชุดทดสอบที่แบ่งตามลำดับเวลา 80/20 ยังไม่ใช่ parity ระหว่าง sklearn กับ ESP32 และยังไม่ใช่ผลบนข้อมูลถนนจริง

ทดสอบ: `tests/test_ai_features.cpp` ตรวจ features, ทศนิยม, baseline, ช่องว่างเวลา, event latch และ smoke โมเดลจริง; CI ตรวจ hash ของ artifacts ด้วย ผลเหล่านี้ยังไม่ใช่ sklearn-vs-ESP32 parity หรือความแม่นยำบนข้อมูลใหม่

สาธิตบนบอร์ด: เปิด Gateway + 2 Node → รอ baseline ประมาณ 60 s ต่อ Node → เห็น rf_risk และ infer_us → วาง MPU นิ่ง/ขยับ/เขย่า เทียบ class, count และ peak ใน log/ThingsBoard → ถอด MPU ต้องได้ Unavailable และต่อกลับต้องสะสมหน้าต่างใหม่ → ตัด Internet ชั่วคราวแล้วตรวจ replay พร้อม event/ts เดิม

ข้อจำกัดโมเดลของเพื่อนยังคงเดิม: shock labels สร้างจาก threshold ในข้อมูลฝึก, การแบ่ง test ยังอยู่ใน session เดิมและมีหน้าต่างซ้อนตรงรอยแบ่ง ยังต้องให้ผู้ฝึกปรับการประเมิน/ส่ง parity vectors และวัด inference/stack/jitter บน ESP32 ก่อนอ้าง E7 ผ่านหรือพร้อม production
