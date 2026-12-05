import argparse
import csv
import json
from itertools import product
from pathlib import Path

import numpy as np
from sklearn.metrics import classification_report, confusion_matrix, f1_score
from sklearn.model_selection import StratifiedKFold, train_test_split
from sklearn.preprocessing import StandardScaler


FEATURES = ("Temperature", "Vibration", "Voltage", "RPM", "DutyCycle")
STATES = ("normal", "imbalance", "overload", "fan_stall", "closed")
SEED = 67
MODEL_DIR = Path(__file__).resolve().parent

def load_dataset(path):
    features, labels = [], []
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        if tuple(reader.fieldnames or ()) != (*FEATURES, "state"):
            raise ValueError(f"Unexpected dataset columns in {path}")
        for row in reader:
            features.append([float(row[feature]) for feature in FEATURES])
            labels.append(STATES.index(row["state"]))

    inputs = np.asarray(features, dtype=np.float32)
    targets = np.asarray(labels, dtype=np.int32)
    if len(targets) != 10_000 or not np.all(np.bincount(targets) == 2_000):
        raise ValueError("Expected 2,000 rows for each of the five states")
    if not np.isfinite(inputs).all():
        raise ValueError("Dataset features must all be finite")
    return inputs, targets


def fit_model(inputs, targets, widths, learning_rate, epochs, seed):
    import tensorflow as tf
    tf.keras.backend.clear_session()
    tf.keras.utils.set_random_seed(seed)
    model = tf.keras.Sequential([
        tf.keras.Input(shape=(len(FEATURES),)),
        *(tf.keras.layers.Dense(width, activation="relu") for width in widths),
        tf.keras.layers.Dense(len(STATES)),
    ])
    model.compile(
        optimizer=tf.keras.optimizers.Adam(learning_rate=learning_rate),
        loss=tf.keras.losses.SparseCategoricalCrossentropy(from_logits=True),
    )
    model.fit(inputs, targets, epochs=epochs, batch_size=64, verbose=0)
    return model


def tune(inputs, targets):
    folds = StratifiedKFold(n_splits=5, shuffle=True, random_state=SEED)
    prepared_folds = []
    for train, validation in folds.split(inputs, targets):
        scaler = StandardScaler().fit(inputs[train])
        prepared_folds.append((
            scaler.transform(inputs[train]), targets[train],
            scaler.transform(inputs[validation]), targets[validation],
        ))

    results = []
    for widths, learning_rate, epochs in product(
        ((8,), (16,), (16, 8)), (0.001, 0.003), (20, 40)
    ):
        scores = []
        for fold, (train_x, train_y, val_x, val_y) in enumerate(prepared_folds):
            model = fit_model(train_x, train_y, widths, learning_rate, epochs, SEED + fold)
            predicted = np.argmax(model.predict(val_x, verbose=0), axis=1)
            scores.append(float(f1_score(val_y, predicted, average="macro", zero_division=0)))

        result = {
            "widths": widths,
            "learning_rate": learning_rate,
            "epochs": epochs,
            "parameter_count": model.count_params(),
            "fold_macro_f1": scores,
            "mean_macro_f1": float(np.mean(scores)),
        }
        results.append(result)
        print(f"{widths=} {learning_rate=} {epochs=} macro-F1={np.mean(scores):.4f}")

    ranked = sorted(results, key=lambda item: (-item["mean_macro_f1"], item["parameter_count"]))
    return ranked[0], ranked


def export_int8(model, inputs, targets, output_path):
    import tensorflow as tf

    rng = np.random.default_rng(SEED)
    calibration = np.concatenate([
        rng.choice(np.flatnonzero(targets == label), size=100, replace=False)
        for label in range(len(STATES))
    ])

    def representative_dataset():
        for index in calibration:
            yield [inputs[index:index + 1].astype(np.float32, copy=False)]

    converter = tf.lite.TFLiteConverter.from_keras_model(model)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = representative_dataset
    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = tf.int8
    converter.inference_output_type = tf.int8
    output_path.write_bytes(converter.convert())


def evaluate_int8(model_path, inputs):
    import tensorflow as tf

    interpreter = tf.lite.Interpreter(model_path=str(model_path))
    interpreter.allocate_tensors()
    input_detail = interpreter.get_input_details()[0]
    output_detail = interpreter.get_output_details()[0]
    scale, zero_point = input_detail["quantization"]
    output_scale, output_zero_point = output_detail["quantization"]
    if (input_detail["dtype"] != np.int8 or output_detail["dtype"] != np.int8
            or scale <= 0 or output_scale <= 0):
        raise ValueError("Expected quantized INT8 input and output")

    quantized = np.clip(np.rint(inputs / scale) + zero_point, -128, 127).astype(np.int8)
    predicted = []
    for row in quantized:
        interpreter.set_tensor(input_detail["index"], row[np.newaxis, :])
        interpreter.invoke()
        logits = interpreter.get_tensor(output_detail["index"])[0]
        predicted.append(int(np.argmax(logits)))

    return predicted, {
        "input_scale": scale,
        "input_zero_point": zero_point,
        "output_scale": output_scale,
        "output_zero_point": output_zero_point,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", type=Path, default=MODEL_DIR.parent / "data/raw/dataset.csv")
    parser.add_argument("--output-dir", type=Path, default=MODEL_DIR / "artifacts")
    args = parser.parse_args()

    inputs, targets = load_dataset(args.dataset)
    dev_x, test_x, dev_y, test_y = train_test_split(
        inputs, targets, test_size=1500, random_state=SEED, stratify=targets
    )
    best, results = tune(dev_x, dev_y)
    scaler = StandardScaler().fit(dev_x)
    scaled_dev = scaler.transform(dev_x)
    model = fit_model(scaled_dev, dev_y, best["widths"], best["learning_rate"], best["epochs"], SEED)

    args.output_dir.mkdir(parents=True, exist_ok=True)
    model_path = args.output_dir / "fan_state_int8.tflite"
    export_int8(model, scaled_dev, dev_y, model_path)
    predicted, quantization = evaluate_int8(model_path, scaler.transform(test_x))
    labels = list(range(len(STATES)))
    summary = {
        "seed": SEED,
        "feature_order": FEATURES,
        "state_order": STATES,
        "scaler_mean": scaler.mean_.tolist(),
        "scaler_scale": scaler.scale_.tolist(),
        "quantization": quantization,
        "selected_configuration": best,
        "cross_validation": results,
        "test_macro_f1": f1_score(test_y, predicted, labels=labels, average="macro", zero_division=0),
        "test_confusion_matrix": confusion_matrix(test_y, predicted, labels=labels).tolist(),
        "test_classification_report": classification_report(
            test_y, predicted, labels=labels, target_names=STATES, output_dict=True, zero_division=0
        ),
    }
    (args.output_dir / "training_report.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"INT8 test macro-F1: {summary['test_macro_f1']:.4f}")
    print(f"Artifacts written to {args.output_dir}")


if __name__ == "__main__":
    main()
