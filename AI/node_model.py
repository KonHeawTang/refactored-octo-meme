from pathlib import Path
import emlearn
import numpy as np
import pandas as pd
from sklearn.ensemble import RandomForestClassifier
from sklearn.metrics import classification_report, confusion_matrix

DATA_DIR = Path("datav2")
OUTPUT_HEADER = Path("coldbox_rf_model.h")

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

def resample_1s(df: pd.DataFrame, cols: list[str], agg: str = "mean", filter_valid: bool = False) -> pd.DataFrame:
    if filter_valid and "valid" in df.columns:
        df = df[df["valid"] == True].copy()
    df["ts"] = pd.to_datetime(df["host_received_utc"]).dt.floor("1s")
    return df.groupby("ts")[cols].agg(agg)

def get_ground_truth_from_folder(folder_name: str) -> int:
    name = folder_name.lower()
    if "spill" in name:
        return 2  # กล้วยเน่า -> เสี่ยงสูง
    if "open" in name and "noopen" not in name:
        return 1  # เปิดฝาค้าง (idleleaveopen) -> เฝ้าระวัง
    if "toggle" in name or "onoff" in name:
        return 1  # เปิดๆปิดๆ (toggle) -> เฝ้าระวัง
    return 0      # กล่องเปล่า/กล้วยปกติ ปิดค้าง -> ปกติ

def load_node_session(session_folder: Path) -> pd.DataFrame:
    ds = pd.read_csv(session_folder / "node1.ds18b20.csv")
    dht = pd.read_csv(session_folder / "node1.dht.csv")
    gas = pd.read_csv(session_folder / "node1.gas.csv")
    ctrl = pd.read_csv(session_folder / "node1.control.csv")

    df_ds = resample_1s(ds, ["temp_c_raw"], agg="mean", filter_valid=True).rename(
        columns={"temp_c_raw": "product_near_temp_c"}
    )
    df_dht = resample_1s(dht, ["temp_c_raw", "rh_pct_raw"], agg="mean", filter_valid=True).rename(
        columns={"temp_c_raw": "box_air_temp_c", "rh_pct_raw": "box_rh_pct"}
    )
    df_gas = resample_1s(gas, ["adc_raw"], agg="mean").rename(columns={"adc_raw": "gas_raw"})
    df_ctrl = resample_1s(ctrl, ["lid_open", "lid_total_ms"], agg="last")

    merged = df_ds.join([df_dht, df_gas, df_ctrl], how="outer").sort_index()
    merged = merged.ffill().dropna(subset=["product_near_temp_c", "box_air_temp_c", "box_rh_pct", "gas_raw", "lid_open"])

    # ใช้ค่าเฉลี่ย 60 วินาทีแรกของแต่ละ session เป็น baseline
    gas_baseline = merged["gas_raw"].iloc[:60].mean()
    merged["gas_ratio"] = (merged["gas_raw"] - gas_baseline) / gas_baseline
    merged["temp_rolling_mean_30s"] = merged["product_near_temp_c"].rolling(30, min_periods=1).mean()
    merged["temp_diff_30s"] = merged["product_near_temp_c"].diff(30).fillna(0.0)
    merged["lid_open_int"] = merged["lid_open"].astype(int)
    merged["lid_total_sec"] = merged["lid_total_ms"] / 1000.0
    merged["session_id"] = session_folder.name
    merged["risk_label"] = get_ground_truth_from_folder(session_folder.name)

    return merged.reset_index()

# โหลดเฉพาะ 11 โฟลเดอร์ที่มี node1.ds18b20.csv
node_folders = sorted([
    p for p in DATA_DIR.iterdir()
    if p.is_dir() and (p / "node1.ds18b20.csv").exists()
])

df_all = pd.concat([load_node_session(f) for f in node_folders], ignore_index=True)

print("=== สรุปจำนวนแถวและป้ายกำกับจริงแต่ละ Session ===")
display(pd.crosstab(df_all["session_id"], df_all["risk_label"]))

# แบ่ง 80% แรก Train / 20% หลัง Test แยกทีละ session
train_list, test_list = [], []
for _, group in df_all.groupby("session_id", sort=False):
    cut = int(len(group) * 0.8)
    train_list.append(group.iloc[:cut])
    test_list.append(group.iloc[cut:])

df_train = pd.concat(train_list, ignore_index=True)
df_test = pd.concat(test_list, ignore_index=True)

X_train = df_train[FEATURE_COLS].astype(np.float32)
y_train = df_train["risk_label"].astype(np.int32)
X_test = df_test[FEATURE_COLS].astype(np.float32)
y_test = df_test["risk_label"].astype(np.int32)

clf = RandomForestClassifier(
    n_estimators=25,
    max_depth=7,
    min_samples_leaf=3,
    class_weight="balanced",
    random_state=42,
)
clf.fit(X_train, y_train)

y_pred = clf.predict(X_test)
print("\n=== Classification Report (โมเดล 1: สภาพสินค้าจริง) ===")
print(classification_report(y_test, y_pred, zero_division=0))

print("=== Confusion Matrix ===")
display(pd.DataFrame(
    confusion_matrix(y_test, y_pred),
    index=["Actual 0 (ปกติ)", "Actual 1 (เฝ้าระวัง)", "Actual 2 (เสี่ยงสูง)"],
    columns=["Pred 0", "Pred 1", "Pred 2"],
))

# Export เป็น float เพื่อให้ ESP32-S3 อ่านทศนิยมตรงกับ Python 100%
c_model = emlearn.convert(clf, method="inline", dtype="float")
c_model.save(file=str(OUTPUT_HEADER), name="coldbox_rf")
print(f"\nสร้างไฟล์สำเร็จ: {OUTPUT_HEADER.resolve()} ({OUTPUT_HEADER.stat().st_size / 1024:.2f} KB)")