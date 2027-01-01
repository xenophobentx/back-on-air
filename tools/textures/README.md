# Split/Second HD Texture Pipeline (`texpipe.py`)

Local offline tool for building custom HD texture packs from **your own copy of Split/Second** without modifying any
game files on disk. Replacement `.dds` textures are loaded on the fly by `dinput8.dll` into `D3DPOOL_DEFAULT`
(**0 MB in 32-bit process VA**).

---

## Using an Existing Texture Pack (No Python Needed)

If you already have a folder of `<16-hex-hash>[_name].dds` replacement textures:
1. Copy the pack folder into `<game>\textures\<pack-name>\` (for example `<game>\textures\hd-pack\`).
2. Enable `texture_override = on` in `splitsecond.conf`.
3. Launch the game and use **`F1` -> `GRAPHICS`**:
   - **`CUSTOM TEXTURES`** (`ON` / `OFF`) — live A/B toggle on the same frame.
   - **`TEXTURE PACK`** (`ALL` or any subfolder inside `textures\`) — switch between installed packs live without
     restarting.

---

## Building Your Own Pack (4 Steps)

### 1. Collect streamed textures in-game (optional, recommended)
1. Install `dinput8.dll` (Back on Air) and enable dumping in `splitsecond.conf`:
   ```ini
   texture_override = on
   texture_dump = on
   ```
   *(Tip: whenever `texture_override = on` at startup, you can also toggle `DUMP TEXTURES` live in-game under
   **`F1` -> `ADVANCED`** without editing `splitsecond.conf`.)*
2. Launch the game and drive the tracks you want to upgrade — streamed high-res textures (roads, buildings, fences,
   barriers) are saved automatically to `<game>\texture-dump\`.
3. Turn `texture_dump = off` (in `F1 -> ADVANCED` or `splitsecond.conf`) so the game stops writing to disk.

### 2. Python environment (once)
If you already have a PyTorch environment (e.g. Automatic1111 / ComfyUI), just run `texpipe.py` using that
environment's `python.exe` — no extra global installs needed.

Otherwise, create an isolated virtual environment (recommended so you don't conflict with other Python tools):
```powershell
python -m venv tex-venv
.\tex-venv\Scripts\Activate.ps1
pip install torch --index-url https://download.pytorch.org/whl/cu121
pip install spandrel pillow scipy "numpy<2"
```
*(For CPU-only / Steam Deck without PyTorch, only `pip install pillow scipy "numpy<2"` is needed to use `--mode detail`.)*

### 3. Top up from `.ark` archives and run the upscaler
First, top up `texture-dump\` with all remaining embedded textures from the track and Power Play `.ark` archives
(shortcuts, Route Changers, alternate routes, destructibles):
```powershell
python tools/textures/texpipe.py dump-arks --game "D:\SteamLibrary\steamapps\common\SplitSecond"
```
*(Add `--include-resident` to also extract shared props and effects from `data/resident.ark`. If the native C++
extractor is built with `make arkdump` on Linux/macOS or `make arkdump-win` for Windows, `dump-arks` uses it
automatically and scans all 18 archives in ~5 seconds instead of pure Python.)*

Tested models have recommended presets (`scale`, `preserve_detail`, `match_luma`) auto-selected by filename (see
`MODEL_PRESETS` at the top of `texpipe.py`; any other model uses `DEFAULT_PRESET`):

| Model | Speed (RTX 3060) | Download | Notes |
|---|---|---|---|
| **`RealESRGAN_x4plus.pth`** | ~1.4 s/tex | [GitHub Release](https://github.com/xinntao/Real-ESRGAN/releases/download/v0.1.0/RealESRGAN_x4plus.pth) | Strongest "remaster" look |
| **`4x-UltraSharpV2_Lite.safetensors`** | ~0.8 s/tex | [Hugging Face](https://huggingface.co/Kim2091/UltraSharpV2) | Modern RealPLKSR, ~1.7x faster, sharper small text |
| **`4x-ClearRealityV1.safetensors`** | ~0.5 s/tex | [Hugging Face](https://huggingface.co/Kim2091/ClearRealityV1) | Ultra-fast SPAN (~3x faster; good for lower-end GPUs) |

**AI upscaling (GPU / CUDA):** writes each `.dds` atomically straight into `<game>\textures\<model-name>\`:
```powershell
python tools/textures/texpipe.py run --game "D:\SteamLibrary\steamapps\common\SplitSecond" --model "path\to\RealESRGAN_x4plus.pth"
```

**Fast non-AI mode (CPU / Steam Deck, no PyTorch required):** multi-threaded DXT de-blocking + Lanczos 2x + subtle
tileable micro-detail into `<game>\textures\detail\`:
```powershell
python tools/textures/texpipe.py run --game "D:\SteamLibrary\steamapps\common\SplitSecond" --mode detail
```

- **Pause anytime with `Ctrl+C`**: atomic `.tmp -> .dds` writes never leave corrupted files, and already-finished
  textures work in-game immediately.
- **Instant resume**: re-running the same command skips existing `.dds` files in `< 1 s` and continues where it left off.

### 4. Play and compare live in-game
Launch Split/Second with `texture_override = on` and open **`F1` -> `GRAPHICS`**:
- **`CUSTOM TEXTURES`** (`ON` / `OFF`) — instant A/B comparison against stock textures on the same frame. *(Loaded
  override textures stay in VRAM while toggling OFF for stutter-free comparison and are freed on level change / device
  Reset.)*
- **`TEXTURE PACK`** (`ALL` or any subfolder inside `textures\`) — switch between different models/packs live without
  restarting.

---

## Storage & VRAM Estimates

- **`texture-dump\`** (all tracks + `.ark` top-up): typically ~0.5–1.5 GB depending on how many tracks you drove.
- **Generated 2x pack (`textures\<pack>\`)**: typically ~2–5 GB on disk (full DXT1/DXT5 mipmap chains).
- **In-game memory**: **0 MB** in the game's 32-bit process VA (all overrides live in `D3DPOOL_DEFAULT` GPU VRAM). A 2x
  pack adds roughly ~300–800 MB of VRAM per track; 4x (`--scale 4`) uses ~4x as much VRAM and is best reserved for
  8 GB+ desktop GPUs.

---

## Advanced: Custom AI / Manual Retexturing
For mixing in hand-edited or diffusion-rerendered PNGs (e.g. ComfyUI / SDXL ControlNet Tile), use the 3-step commands:
```powershell
python tools/textures/texpipe.py extract --dump-dir "<game>\texture-dump" --work work\pack
python tools/textures/texpipe.py process --work work\pack --mode spandrel --model "RealESRGAN_x4plus.pth" --skip-existing
# Place any custom <16-hex-hash>.png overrides into work\pack\custom\
python tools/textures/texpipe.py pack --work work\pack --custom-dir work\pack\custom --out "<game>\textures\custom"
```

---

## Troubleshooting

- **`CUSTOM TEXTURES` shows `RESTART NEEDED` in the F1 menu:** `texture_override` was `off` when the game started, so
  the D3D9 hooks and texture index were not installed. Restart the game once after enabling it.
- **`CUDA out of memory` during `texpipe.py run`:** `texpipe.py` automatically retries with a smaller tile size down to
  128 px. You can also pass `--tile-size 256` explicitly on 4–6 GB GPUs.
- **Black / NaN squares with a third-party model:** pass `--no-fp16` (some transformer or custom models require FP32).
- **More than 15 subfolders in `textures\`:** the in-game `TEXTURE PACK` menu lists `ALL` plus the first 15
  alphabetical subfolders. All subfolders are still merged into `ALL` (a warning is written to `splitsecond-patch.log`).
