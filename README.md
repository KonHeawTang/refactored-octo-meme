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

ยังเป็นต้นแบบ: ใช้ RAM buffer และ ESP-NOW ยังไม่เข้ารหัส สาขา train-model มี RF inference บน Gateway แต่ยังต้องตรวจความตรงกันของ features กับโมเดลที่ฝึกใหม่ ผลนี้ยังไม่ใช่การรับรองความสดสินค้า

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
| Gateway | VehicleSensorTask | 1 | 2 | 4096 | DHT/I2C; ตรวจรอบทุก 20 ms (อัตรา acquisition เดิมยังคงอยู่) |
| Gateway | AITask | 1 | 1 | 8192 | รับ sample จาก Queue และ inference นอก state mutex |

Priority ตัวเลขสูงทำงานก่อนเมื่อพร้อมรัน การแบ่ง core เป็นของ tasks แอป ไม่ได้ย้าย system tasks ของ Wi-Fi/FreeRTOS ทั้งหมด การอ่าน sensor และ AI ยังคงเป็นคนละ task แม้อยู่ core เดียวกัน

Node data flow: SensorTask → latest-value Queue (1) → LidControlTask → outgoing Queue (4) → CommunicationTask → ring buffer (16) → ESP-NOW; LDR ISR → event Queue (8) → LidControlTask. ACK callback → ACK Queue (8) → CommunicationTask. Status/report ใช้ latest-value Queue ขนาด 1; LogTask ช้าไม่ขวางการควบคุม ข้อมูลรายงานที่ยังไม่ได้แสดงอาจถูกแทนที่ ส่วน outgoing Queue เต็มจะเพิ่ม Dropped

Gateway data flow: ESP-NOW callback → RX Queue (32) → NodeDataTask → ACK + AI Queue (32) → AITask. Pending samples แยกต่อ Node (32) และ vehicle snapshot ใช้ state mutex เฉพาะช่วงสั้น; ไม่มี network/sensor I/O หรือ inference ใน mutex. AI Queue เต็มยัง ACK ข้อมูลที่รับเก็บแล้ว โดย sample นั้นมี risk unavailable; ไม่รายงานเป็นปกติ ผล AI ผูกกับ boot/seq ของ sample และไม่เขียนทับผลล่าสุดจากคนละ sample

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
