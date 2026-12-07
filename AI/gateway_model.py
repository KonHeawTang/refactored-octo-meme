from pathlib import Path
import emlearn
import numpy as np
import pandas as pd
from sklearn.ensemble import RandomForestClassifier
from sklearn.metrics import classification_report, confusion_matrix

DATA_DIR = Path("datav2")
SHOCK_HEADER = Path("gateway_shock_model.h")

WINDOW_SIZE = 25   # 0.5 วินาที ที่ 50 Hz
STRIDE = 10        # เลื่อนหน้าต่างทุก 0.2 วินาที (5 Hz prediction rate)

SHOCK_FEATURES = [
    "norm_mean",     # ค่าเฉลี่ยขนาดความเร่งรวม (g)
    "norm_std",      # ส่วนเบี่ยงเบนมาตรฐานความเร่ง (วัดความสั่นต่อเนื่อง)
    "norm_max",      # ยอดความเร่งสูงสุดในหน้าต่าง (g)
    "norm_min",      # ค่าความเร่งต่ำสุดในหน้าต่าง (จังหวะลอยตัว/ตก)
    "dyn_peak",      # แรงกระชากสูงสุดหลังหักแรงโน้มถ่วง max(|norm - 1.0|)
    "jerk_max",      # อัตราการเปลี่ยนความเร่งสูงสุดระหว่าง sample ติดกัน
    "gyro_rms",      # ความเร็วเชิงมุมรวมเฉลี่ย sqrt(gx^2 + gy^2 + gz^2)
]

def extract_windows_from_session(folder: Path, session_type: str) -> pd.DataFrame:
    df = pd.read_csv(folder / "gateway.mpu6050.csv")
    df = df[df["valid"] == True].copy().reset_index(drop=True)

    # คำนวณค่าพื้นฐานต่อ sample
    ax, ay, az = df["ax_g"].values, df["ay_g"].values, df["az_g"].values
    norm = df["accel_norm_g"].values
    dyn = np.abs(norm - 1.0)
    jerk = np.abs(np.diff(norm, prepend=norm[0]))

    # แปลง gyro raw เป็น deg/s (ช่วง +-500 dps -> 65.5 LSB/dps ตามโค้ด collector)
    gx = df["gx_raw"].values / 65.5
    gy = df["gy_raw"].values / 65.5
    gz = df["gz_raw"].values / 65.5
    gyro_mag = np.sqrt(gx**2 + gy**2 + gz**2)

    rows = []
    for start in range(0, len(df) - WINDOW_SIZE + 1, STRIDE):
        end = start + WINDOW_SIZE
        w_norm = norm[start:end]
        w_dyn = dyn[start:end]
        w_jerk = jerk[start:end]
        w_gyro = gyro_mag[start:end]

        feat = {
            "norm_mean": float(np.mean(w_norm)),
            "norm_std": float(np.std(w_norm)),
            "norm_max": float(np.max(w_norm)),
            "norm_min": float(np.min(w_norm)),
            "dyn_peak": float(np.max(w_dyn)),
            "jerk_max": float(np.max(w_jerk)),
            "gyro_rms": float(np.sqrt(np.mean(w_gyro**2))),
            "session_type": session_type,
        }

        # กำหนดป้ายกำกับ 3 คลาส (0: นิ่ง, 1: เคลื่อนไหวปกติ/เดิน, 2: กระแทก/เคลื่อนไหวแรง)
        # หมายเหตุ: ไม่เหมาทั้งไฟล์ shock เป็นคลาส 2 แต่คัดจากช่วงที่มีแรงกระชาก/การหมุนจริงในไฟล์นั้น
        if session_type == "stilled":
            label = 0
        elif session_type == "walk":
            label = 1 if (feat["dyn_peak"] > 0.08 or feat["gyro_rms"] > 15.0) else 0
        else:  # session_type == "shock"
            if feat["dyn_peak"] >= 0.65 or feat["jerk_max"] >= 0.45:
                label = 2  # ช่วงกระแทก/กระโดด/เขย่าแรงจริง
            elif feat["dyn_peak"] >= 0.10 or feat["gyro_rms"] >= 15.0:
                label = 1  # ช่วงเดิน/เตรียมตัวระหว่างรอบ
            else:
                label = 0  # ช่วงยืนพักนิ่งในไฟล์ shock

        feat["motion_label"] = label
        rows.append(feat)

    return pd.DataFrame(rows)

# โหลดทั้ง 3 รอบของ Gateway
gw_sessions = [
    (DATA_DIR / "(gateway_stilled)-idle", "stilled"),
    (DATA_DIR / "(gateway_walk)-walking", "walk"),
    (DATA_DIR / "(gateway_shock)-shock", "shock"),
]

df_mpu_all = pd.concat([extract_windows_from_session(p, t) for p, t in gw_sessions], ignore_index=True)

print("=== จำนวนหน้าต่าง (0.5s window) แยกตามไฟล์และคลาสจริง ===")
display(pd.crosstab(df_mpu_all["session_type"], df_mpu_all["motion_label"]))

# แบ่ง Train 80% / Test 20% ตามลำดับเวลาในแต่ละ session
train_w, test_w = [], []
for _, group in df_mpu_all.groupby("session_type", sort=False):
    cut = int(len(group) * 0.8)
    train_w.append(group.iloc[:cut])
    test_w.append(group.iloc[cut:])

df_mpu_train = pd.concat(train_w, ignore_index=True)
df_mpu_test = pd.concat(test_w, ignore_index=True)

X_train_m = df_mpu_train[SHOCK_FEATURES].astype(np.float32)
y_train_m = df_mpu_train["motion_label"].astype(np.int32)
X_test_m = df_mpu_test[SHOCK_FEATURES].astype(np.float32)
y_test_m = df_mpu_test["motion_label"].astype(np.int32)

clf_shock = RandomForestClassifier(
    n_estimators=20,
    max_depth=6,
    min_samples_leaf=2,
    class_weight="balanced",
    random_state=42,
)
clf_shock.fit(X_train_m, y_train_m)

y_pred_m = clf_shock.predict(X_test_m)
print("\n=== Classification Report (โมเดล 2: Gateway MPU-6050 Shock) ===")
print(classification_report(y_test_m, y_pred_m, zero_division=0))

print("=== Confusion Matrix (โมเดล 2) ===")
display(pd.DataFrame(
    confusion_matrix(y_test_m, y_pred_m),
    index=["Actual 0 (นิ่ง)", "Actual 1 (เคลื่อนไหวปกติ)", "Actual 2 (กระแทกแรง/Shock)"],
    columns=["Pred 0", "Pred 1", "Pred 2"],
))

# Export โมเดลที่ 2 เป็นภาษา C (float)
c_shock = emlearn.convert(clf_shock, method="inline", dtype="float")
c_shock.save(file=str(SHOCK_HEADER), name="gateway_shock")
print(f"\nสร้างไฟล์สำเร็จ: {SHOCK_HEADER.resolve()} ({SHOCK_HEADER.stat().st_size / 1024:.2f} KB)")

# สร้างชุดทดสอบเทียบผล PC - ESP32 (Parity Check) ตามที่เพื่อนขอ
parity_df = X_test_m.copy()
parity_df["expected_class"] = y_pred_m
parity_df.to_csv("shock_pc_parity_test.csv", index=False)
print("บันทึกชุดทดสอบเทียบผล PC-ESP32: shock_pc_parity_test.csv เรียบร้อย")