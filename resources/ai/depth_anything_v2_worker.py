from __future__ import annotations

import argparse
import hashlib
import importlib.metadata
import json
import os
import sys
from datetime import datetime, timezone
from pathlib import Path

MODEL_REPO = "depth-anything/Depth-Anything-V2-Small-hf"
MODEL_REVISION = "5426e4f0f36572d16453bbda7a8389317b1bef99"
MODEL_FILE = "model.safetensors"
MODEL_SIZE_BYTES = 99_173_660
MODEL_SHA256 = "3152477ce0d8d6978d76b995120de97cb5b928701fd0f817769f59e249a16b70"


def verify_model_file(model_dir: Path) -> Path:
    model_file = model_dir / MODEL_FILE
    if not model_file.is_file():
        raise RuntimeError(f"The model checkpoint is missing: {model_file}")
    if model_file.stat().st_size != MODEL_SIZE_BYTES:
        raise RuntimeError(
            f"Unexpected model size: {model_file.stat().st_size} bytes; "
            f"expected {MODEL_SIZE_BYTES}."
        )

    digest = hashlib.sha256()
    with model_file.open("rb") as stream:
        for block in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            digest.update(block)
    actual = digest.hexdigest()
    if actual != MODEL_SHA256:
        raise RuntimeError(
            f"Model SHA-256 mismatch. Expected {MODEL_SHA256}, received {actual}."
        )
    return model_file


def download_model(model_dir: Path) -> None:
    from huggingface_hub import snapshot_download

    snapshot_download(
        repo_id=MODEL_REPO,
        revision=MODEL_REVISION,
        local_dir=str(model_dir),
        allow_patterns=["config.json", "preprocessor_config.json", MODEL_FILE],
        max_workers=4,
    )
    verify_model_file(model_dir)


def choose_device(torch) -> str:
    if torch.cuda.is_available():
        return "cuda"
    xpu = getattr(torch, "xpu", None)
    if xpu is not None and xpu.is_available():
        return "xpu"
    return "cpu"


def load_model(model_dir: Path):
    import torch
    from transformers import AutoImageProcessor, AutoModelForDepthEstimation

    device = choose_device(torch)
    processor = AutoImageProcessor.from_pretrained(
        str(model_dir),
        local_files_only=True,
        use_fast=False,
    )
    model = AutoModelForDepthEstimation.from_pretrained(
        str(model_dir),
        local_files_only=True,
        use_safetensors=True,
    )
    model.to(device)
    model.eval()
    return torch, processor, model, device


def run_inference(image, processor, model, torch, device):
    import torch.nn.functional as functional

    inputs = processor(images=image, return_tensors="pt")
    inputs = {name: tensor.to(device) for name, tensor in inputs.items()}
    with torch.inference_mode():
        output = model(**inputs)
        predicted = output.predicted_depth
        resized = functional.interpolate(
            predicted.unsqueeze(1),
            size=(image.height, image.width),
            mode="bicubic",
            align_corners=False,
        ).squeeze(0).squeeze(0)
    if not torch.isfinite(resized).all():
        raise RuntimeError("The model produced non-finite depth values.")
    if float(resized.max() - resized.min()) <= 1e-8:
        raise RuntimeError("The model produced a constant depth map during the smoke test.")
    return resized


def dependency_inventory() -> list[dict[str, str]]:
    inventory = []
    for distribution in importlib.metadata.distributions():
        metadata = distribution.metadata
        name = metadata.get("Name") or "unknown"
        license_value = metadata.get("License") or ""
        license_expression = metadata.get("License-Expression") or ""
        project_urls = metadata.get_all("Project-URL") or []
        inventory.append(
            {
                "name": name,
                "version": distribution.version,
                "license": license_value,
                "license_expression": license_expression,
                "project_urls": "; ".join(project_urls),
            }
        )
    return sorted(inventory, key=lambda item: item["name"].casefold())


def self_test(model_dir: Path, manifest_path: Path, requirements_lock: Path) -> None:
    import numpy as np
    import torch
    from PIL import Image, ImageDraw

    verify_model_file(model_dir)
    torch.set_num_threads(max(1, min(os.cpu_count() or 1, 8)))
    torch, processor, model, device = load_model(model_dir)

    image = Image.new("RGB", (384, 512), (28, 28, 28))
    draw = ImageDraw.Draw(image)
    draw.rectangle((36, 44, 342, 468), fill=(210, 210, 210))
    draw.ellipse((96, 100, 286, 290), fill=(80, 80, 80))
    draw.rectangle((126, 285, 256, 438), fill=(145, 145, 145))
    depth = run_inference(image, processor, model, torch, device)
    depth_array = depth.detach().to("cpu").numpy()
    depth_min = float(np.min(depth_array))
    depth_max = float(np.max(depth_array))
    if depth_array.shape != (image.height, image.width):
        raise RuntimeError(f"Unexpected smoke-test depth dimensions: {depth_array.shape}")

    lock_digest = hashlib.sha256(requirements_lock.read_bytes()).hexdigest()
    manifest = {
        "model": MODEL_REPO,
        "model_revision": MODEL_REVISION,
        "model_file": MODEL_FILE,
        "model_size_bytes": MODEL_SIZE_BYTES,
        "model_sha256": MODEL_SHA256,
        "model_license": "Apache-2.0",
        "python_version": ".".join(map(str, sys.version_info[:3])),
        "torch_version": str(torch.__version__),
        "transformers_version": __import__("transformers").__version__,
        "safetensors_version": __import__("safetensors").__version__,
        "pillow_version": __import__("PIL").__version__,
        "huggingface_hub_version": __import__("huggingface_hub").__version__,
        "numpy_version": np.__version__,
        "uv_version": os.environ.get("TRI_PLAYER_UV_VERSION", "unknown"),
        "dependency_lock_file": requirements_lock.name,
        "dependency_lock_sha256": lock_digest,
        "dependency_inventory": dependency_inventory(),
        "device": device,
        "smoke_test_dimensions": [image.width, image.height],
        "smoke_test_depth_range": [depth_min, depth_max],
        "inference_test_passed": True,
        "installed_at_utc": datetime.now(timezone.utc).isoformat(),
    }
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"DEPTH_DEVICE={device}")
    print(f"DEPTH_TEST_RANGE={depth_min:.6f},{depth_max:.6f}")
    print("DEPTH_INFERENCE_TEST=passed")


def infer_file_loaded(input_path: Path, output_path: Path, processor, model, torch, device):
    import numpy as np
    from PIL import Image

    print("DEPTH_STAGE=Running depth inference on the image...", flush=True)
    with Image.open(input_path) as source:
        image = source.convert("RGB")
    depth = run_inference(image, processor, model, torch, device)
    depth_array = depth.detach().to("cpu").numpy()
    low = float(np.min(depth_array))
    high = float(np.max(depth_array))
    if input_path.resolve() == output_path.resolve():
        raise RuntimeError("The depth output path must not overwrite the original image.")
    print("DEPTH_STAGE=Writing 16-bit depth PNG...", flush=True)
    normalized = np.zeros_like(depth_array, dtype=np.uint16)
    if high > low:
        normalized = np.clip((depth_array - low) / (high - low) * 65535.0, 0, 65535).astype(np.uint16)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(normalized).save(output_path, format="PNG")
    print("DEPTH_STAGE=Verifying depth PNG dimensions and encoding...", flush=True)
    with Image.open(output_path) as saved:
        if saved.format != "PNG" or saved.size != image.size or saved.mode not in ("I;16", "I"):
            raise RuntimeError(
                f"The saved depth map failed PNG/16-bit/dimension verification: "
                f"format={saved.format}, mode={saved.mode}, size={saved.size}."
            )
    return image.width, image.height, low, high


def infer_file(model_dir: Path, input_path: Path, output_path: Path) -> None:
    print("DEPTH_STAGE=Loading Depth Anything V2 Small model...", flush=True)
    torch, processor, model, device = load_model(model_dir)
    width, height, low, high = infer_file_loaded(input_path, output_path, processor, model, torch, device)
    print(f"DEPTH_DEVICE={device}", flush=True)
    print(f"DEPTH_DIMENSIONS={width}x{height}", flush=True)
    print("DEPTH_ENCODING=PNG16", flush=True)
    print(f"DEPTH_RANGE={low:.6f},{high:.6f}", flush=True)
    print(f"DEPTH_OUTPUT={output_path}", flush=True)


def serve_model(model_dir: Path) -> int:
    import torch

    try:
        verify_model_file(model_dir)
        torch.set_num_threads(max(1, min(os.cpu_count() or 1, 8)))
        print("DEPTH_STAGE=Loading Depth Anything V2 Small model...", flush=True)
        torch, processor, model, device = load_model(model_dir)
        print(f"DEPTH_READY\t{device}", flush=True)
        for request_line in sys.stdin:
            try:
                request = json.loads(request_line)
                command = request.get("command")
                if command == "shutdown":
                    break
                if command != "infer":
                    raise RuntimeError("Unsupported depth worker command.")
                input_path = Path(request["input"])
                output_path = Path(request["output"])
                width, height, low, high = infer_file_loaded(
                    input_path, output_path, processor, model, torch, device
                )
                print(
                    f"DEPTH_RESULT\t{width}\t{height}\t{low:.6f}\t{high:.6f}",
                    flush=True,
                )
            except Exception as error:
                message = str(error).replace("\t", " ").replace("\r", " ").replace("\n", " ")
                print(f"DEPTH_FAILED\t{message}", flush=True)
                print(f"Depth inference request failed: {message}", file=sys.stderr, flush=True)
        del model
        del processor
        if device == "cuda" and torch.cuda.is_available():
            torch.cuda.empty_cache()
        elif device == "xpu" and getattr(torch, "xpu", None) is not None:
            torch.xpu.empty_cache()
        print("DEPTH_STOPPED", flush=True)
        return 0
    except Exception as error:
        message = str(error).replace("\t", " ").replace("\r", " ").replace("\n", " ")
        print(f"DEPTH_ERROR\t{message}", flush=True)
        print(f"Depth model service failed: {message}", file=sys.stderr, flush=True)
        return 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--install-and-test", action="store_true")
    parser.add_argument("--serve", action="store_true")
    parser.add_argument("--model-dir", type=Path, required=True)
    parser.add_argument("--manifest-path", type=Path)
    parser.add_argument("--requirements-lock", type=Path)
    parser.add_argument("--input", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()

    try:
        if args.install_and_test:
            if args.manifest_path is None or args.requirements_lock is None:
                raise RuntimeError("--manifest-path and --requirements-lock are required with --install-and-test.")
            download_model(args.model_dir)
            self_test(args.model_dir, args.manifest_path, args.requirements_lock)
            return 0
        if args.serve:
            return serve_model(args.model_dir)
        if args.input is None or args.output is None:
            raise RuntimeError("Pass --install-and-test or both --input and --output.")
        infer_file(args.model_dir, args.input, args.output)
        return 0
    except Exception as error:
        print(f"DEPTH_ERROR={error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
