# AI Models, Runtime, and Licensing

## Scope and project license boundary

Tri_Player application code is licensed under **GPL-3.0-only**. The complete license is provided in the repository-root `LICENSE`.

This document records the licensing and dependency review for the optional Depth Anything V2 Small inference component. It covers the selected model, its runtime, and the Python packages used by the implementation. It does not relicense third-party code, model checkpoints, or runtime components as GPL.

Tri_Player currently uses **Depth Anything V2 Small exclusively**. No other depth-estimation, segmentation, or inpainting models are installed or offered by this component.

Inference runs in a separate Python environment and worker process, independently of the main Tri_Player executable.

## Selected model: Depth Anything V2 Small

- Upstream repository: https://github.com/DepthAnything/Depth-Anything-V2
- Project website: https://depth-anything-v2.github.io/
- Official Hugging Face checkpoint: https://huggingface.co/depth-anything/Depth-Anything-V2-Small-hf
- Checkpoint revision: `5426e4f0f36572d16453bbda7a8389317b1bef99`
- Checkpoint file: `model.safetensors`
- Model license: **Apache-2.0**
- Upstream implementation license: **Apache-2.0**

Only the Small variant is used. Base, Large, and Giant variants are not included or substituted.

The application uses the Hugging Face Transformers implementation rather than the original OpenCV inference implementation. The model produces depth estimates that Tri_Player converts into persistent 16-bit grayscale depth maps for its 2.5D image reconstruction pipeline.

The official Hugging Face Small checkpoint is identified as Apache-2.0. Preserve the model's license and attribution notices with the installed model metadata.

## Runtime and dependencies

The isolated inference environment uses the following pinned runtime and package versions:

| Component | Version | License |
|---|---|---|
| Python | 3.12.16 | Python Software Foundation License |
| uv | 0.13.14 | Apache-2.0 |
| PyTorch | 2.15.0 (accelerator-selected wheel) | BSD-3-Clause |
| Transformers | 5.27.0 | Apache-2.0 |
| SafeTensors | 0.8.0 | Apache-2.0 |
| Pillow | 13.0.0 | MIT-CMU |
| Hugging Face Hub | 2.7.0 | Apache-2.0 |
| NumPy | 2.5.5 | BSD-3-Clause |

The installer asks uv to select a supported PyTorch accelerator package automatically. At runtime the worker selects CUDA first, then Intel XPU when available, and otherwise CPU inference.

The above is the explicitly selected runtime package set, not a complete inventory of every transitive dependency or bundled native library. The resolved environment must be inventoried separately before redistribution.

## Runtime isolation and licensing boundary

The inference worker runs in a separate process and communicates with Tri_Player through a narrow local interface.

This architecture avoids statically linking the model runtime into the Tri_Player executable and keeps third-party inference implementation code outside the GPL-covered application source.

The process boundary is a risk-reduction measure, not a legal guarantee that every combination of components constitutes a separate work. Distribution of a combined application should be reviewed by qualified counsel if licensing uncertainty remains.

Tri_Player's GPL-3.0-only license does not automatically extend to the model, Python runtime, PyTorch, Transformers, or other third-party packages.

Third-party license and attribution obligations must be retained independently.

## Installation and distribution requirements

1. Keep the Python environment, downloaded checkpoint, and runtime assets outside the source repository and ordinary application build output.
2. Install the selected checkpoint from its official Hugging Face repository and pinned revision.
3. Verify downloaded files against recorded hashes before marking installation complete.
4. Record the installed runtime versions and resolved dependency inventory.
5. Preserve license texts, copyright notices, and attribution for the model and all applicable packages.
6. Record the selected PyTorch build and any accelerator runtime components, including applicable NVIDIA CUDA or Intel XPU notices.
7. Do not redistribute the model checkpoint, Python packages, or native runtime components without checking their individual redistribution terms.
8. Do not silently change model variants, checkpoint revisions, package versions, or runtime backends.
9. Keep model installation, updates, and removal separate from user-created depth maps and other user data.
10. Do not download training datasets as part of normal inference setup.

## Licensing review status

| Component | Current finding | Release requirement |
|---|---|---|
| Depth Anything V2 Small | Apache-2.0 | Preserve notices; pin revision and verify hash |
| Python | PSF license | Preserve applicable notices |
| PyTorch | BSD-3-Clause | Include applicable notices and audit bundled runtime components |
| Transformers | Apache-2.0 | Preserve notices |
| SafeTensors | Apache-2.0 | Preserve notices |
| Pillow | MIT-CMU | Preserve notices |
| Hugging Face Hub | Apache-2.0 | Preserve notices |
| NumPy | BSD-3-Clause | Preserve notices |
| uv | Apache-2.0 | Preserve notices |
| Transitive dependencies | Resolved through the pinned environment | Generate complete license/SBOM inventory |
| Accelerator runtime components | NVIDIA CUDA or Intel XPU libraries, when selected by the PyTorch installation | Review exact installed component licenses and redistribution terms |

A complete release inventory should be generated from the actual installed environment rather than relying solely on this direct-dependency table.

## Source references

- Depth Anything V2 repository: https://github.com/DepthAnything/Depth-Anything-V2
- Depth Anything V2 project: https://depth-anything-v2.github.io/
- Official Small checkpoint: https://huggingface.co/depth-anything/Depth-Anything-V2-Small-hf
- Apache License 2.0: https://www.apache.org/licenses/LICENSE-2.0
- PyTorch: https://github.com/pytorch/pytorch
- Transformers: https://github.com/huggingface/transformers
- SafeTensors: https://github.com/huggingface/safetensors
- Pillow: https://github.com/python-pillow/Pillow
- Hugging Face Hub: https://github.com/huggingface/huggingface_hub
- NumPy: https://github.com/numpy/numpy
- uv: https://github.com/astral-sh/uv
