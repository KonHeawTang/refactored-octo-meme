from pathlib import Path
import emlearn
import numpy as np
import pandas as pd
from sklearn.ensemble import RandomForestClassifier
from sklearn.metrics import classification_report, confusion_matrix

# ==========================================
# 1. ตั้งค่า Path และโหมดการสร้าง Label
# ==========================================
DATA_DIR = Path("data")                     # เปลี่ยนเป็น path โฟลเดอร์ที่เก็บ node2_test01..06
OUTPUT_HEADER = Path("coldbox_rf_model.h")  # ชื่อไฟล์ .h ที่จะ export สำหรับ ESP32
COLD_MODE = False                           # False = รอบทดสอบอุณหภูมิห้อง | True = รอบใส่เจลเย็น/สินค้าจริง (6°C / 8°C)

FEATURE_COLS = [
    "product_near_temp_c",
    "box_air_temp_c",
    "box_rh_pct",
    "gas_ratio",
    "temp_rolling_mean_30s",
    "temp_diff_30s",
    "lid_open_int",
    "lid_total_sec",
]

# ==========================================
# 2. ฟังก์ชันโหลดและรวมไฟล์ CSV ราย 1 วินาที
# ==========================================
def resample_1s(df: pd.DataFrame, cols: list[str], agg: str = "mean", filter_valid: bool = False) -> pd.DataFrame:
    if filter_valid and "valid" in df.columns:
        df = df[df["valid"] == True].copy()
    df["ts"] = pd.to_datetime(df["host_received_utc"]).dt.floor("1s")
    return df.groupby("ts")[cols].agg(agg)

def load_and_merge_session(session_folder: Path) -> pd.DataFrame:
    ds = pd.read_csv(session_folder / "node2.ds18b20.csv")
    dht = pd.read_csv(session_folder / "node2.dht.csv")
    gas = pd.read_csv(session_folder / "node2.gas.csv")
    ctrl = pd.read_csv(session_folder / "node2.control.csv")

    df_ds = resample_1s(ds, ["temp_c_raw"], agg="mean", filter_valid=True).rename(
        columns={"temp_c_raw": "product_near_temp_c"}
    )
    df_dht = resample_1s(dht, ["temp_c_raw", "rh_pct_raw"], agg="mean", filter_valid=True).rename(
        columns={"temp_c_raw": "box_air_temp_c", "rh_pct_raw": "box_rh_pct"}
    )
    df_gas = resample_1s(gas, ["adc_raw"], agg="mean").rename(columns={"adc_raw": "gas_raw"})

    ctrl_cols = [c for c in ["lid_open", "lid_total_ms", "product_fresh"] if c in ctrl.columns]
    df_ctrl = resample_1s(ctrl, ctrl_cols, agg="last")

    merged = df_ds.join([df_dht, df_gas, df_ctrl], how="outer").sort_index()
    merged = merged.ffill().dropna(subset=["product_near_temp_c", "gas_raw"])

    # Feature Engineering
    gas_baseline = merged["gas_raw"].iloc[:60].mean()
    merged["gas_ratio"] = (merged["gas_raw"] - gas_baseline) / gas_baseline
    merged["temp_rolling_mean_30s"] = merged["product_near_temp_c"].rolling(30, min_periods=1).mean()
    merged["temp_diff_30s"] = merged["product_near_temp_c"].diff(30).fillna(0.0)
    merged["session_id"] = session_folder.name

    return merged.reset_index()

def assign_risk_label(row: pd.Series, cold_mode: bool = False) -> int:
    if cold_mode:
        if row["product_fresh"] is False or row["product_near_temp_c"] >= 8.0 or row["gas_ratio"] >= 0.15:
            return 2
        if row["product_near_temp_c"] >= 6.0 or row["lid_open_int"] == 1:
            return 1
        return 0

    if row["product_fresh"] is False or row["gas_ratio"] >= 0.15:
        return 2
    if row["lid_open_int"] == 1 or row["temp_diff_30s"] >= 0.3:
        return 1
    return 0

# ==========================================
# 3. สร้างตารางรวมและแบ่ง Train / Test
# ==========================================
sessions = [
    load_and_merge_session(folder)
    for folder in sorted(DATA_DIR.glob("node2_test*"))
    if folder.is_dir() and (folder / "node2.ds18b20.csv").exists()
]

if not sessions:
    raise FileNotFoundError(f"ไม่พบโฟลเดอร์ node2_test* ใน {DATA_DIR.resolve()}")

df_all = pd.concat(sessions, ignore_index=True)
df_clean = df_all.dropna(
    subset=[
        "product_near_temp_c", "box_air_temp_c", "box_rh_pct",
        "gas_ratio", "temp_rolling_mean_30s", "temp_diff_30s",
        "lid_open", "lid_total_ms",
    ]
).copy()

df_clean["lid_open_int"] = df_clean["lid_open"].astype(int)
df_clean["lid_total_sec"] = df_clean["lid_total_ms"] / 1000.0
df_clean["risk_label"] = df_clean.apply(assign_risk_label, cold_mode=COLD_MODE, axis=1)

print("=== จำนวนข้อมูลแต่ละคลาสแยกตาม Session ===")
display(pd.crosstab(df_clean["session_id"], df_clean["risk_label"]))

# แบ่ง 80% แรก Train / 20% หลัง Test แยกทีละ session
train_list, test_list = [], []
for _, group in df_clean.groupby("session_id", sort=False):
    cut = int(len(group) * 0.8)
    train_list.append(group.iloc[:cut])
    test_list.append(group.iloc[cut:])

df_train = pd.concat(train_list, ignore_index=True)
df_test = pd.concat(test_list, ignore_index=True)

X_train = df_train[FEATURE_COLS].astype(np.float32)
y_train = df_train["risk_label"].astype(np.int32)
X_test = df_test[FEATURE_COLS].astype(np.float32)
y_test = df_test["risk_label"].astype(np.int32)

# ==========================================
# 4. เทรน Random Forest, วัดผล และ Export .h
# ==========================================
clf = RandomForestClassifier(
    n_estimators=25,
    max_depth=7,
    min_samples_leaf=3,
    class_weight="balanced",
    random_state=42,
)
clf.fit(X_train, y_train)

y_pred = clf.predict(X_test)
print("\n=== Classification Report (Test Set) ===")
print(classification_report(y_test, y_pred, zero_division=0))

print("=== Confusion Matrix ===")
cm_df = pd.DataFrame(
    confusion_matrix(y_test, y_pred),
    index=["Actual 0 (ปกติ)", "Actual 1 (เฝ้าระวัง)", "Actual 2 (เสี่ยงสูง)"],
    columns=["Pred 0", "Pred 1", "Pred 2"],
)
display(cm_df)

c_model = emlearn.convert(clf, method="inline")
c_model.save(file=str(OUTPUT_HEADER), name="coldbox_rf")
print(f"\nสร้างไฟล์สำเร็จ: {OUTPUT_HEADER.resolve()} ({OUTPUT_HEADER.stat().st_size / 1024:.2f} KB)")