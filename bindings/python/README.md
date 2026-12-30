# rumi (python)

Python bindings for Rumi, stateless raster storage for AI4EO. Rumi stores images as
`(B, Y, X)` and time series as `(T, B, Y, X)`.

```bash
pip install rumi-eo
```

Compress the frames with `rumi.geozl` before writing them. It is the GeoZL linked
into Rumi, with the codecs of the `geozl` package, which you do not need to install.

```python
from rumi import geozl

chain = geozl.chain(geozl.Planar(), geozl.openzl.Zigzag(), geozl.openzl.Zstd())
for frame in frames:
    frame.compressed = geozl.compress(frame.data, chain)
```

Rumi supports Linux, macOS and Windows, on Python 3.11 to 3.15. The
format and APIs may change before 1.0. See the
[project README](https://github.com/asterisk-labs/rumi) for examples and the
[format specification](https://github.com/asterisk-labs/rumi/blob/main/SPEC.md)
for the wire format.

Reads return NumPy by default. PyTorch, JAX and TensorFlow results use DLPack;
`framework="dlpack"` returns the one-shot producer itself. Compatibility is
checked before opening the source, and Rumi never casts a dtype to make it fit.

## Reading into a GPU

Pass `device=` to read into GPU memory. The names are PyTorch's own, and the result
reaches the framework through DLPack without a copy.

| `device` | GPU | System |
| --- | --- | --- |
| `"cuda"` or `"cuda:N"` | NVIDIA | Linux and Windows |
| `"cuda"` or `"cuda:N"`, once PyTorch for AMD is loaded | AMD | Linux x86-64 |
| `"xpu"` or `"xpu:N"` | Intel | Linux and Windows |
| `"mps"` | Apple | macOS |

Without `:N` the read goes to the current device. An NVIDIA read needs no PyTorch, so
JAX and CuPy can use it too. An Intel read does, because the samples go into memory that
the current `torch.xpu` stream can read. `framework="torch"` loads PyTorch by itself.
With `framework="dlpack"`, import PyTorch for AMD before the read.

```python
chip = rumi.read(path, header, framework="torch", device="cuda:0",
                 window=(row, column, height, width))

jax_chip = rumi.read(path, header, framework="jax", device="cuda:0",
                     window=(row, column, height, width))

cupy_chip = cupy.from_dlpack(rumi.read(
    path, header, framework="dlpack", device="cuda:0",
    window=(row, column, height, width)))

xpu_chip = rumi.read(path, header, framework="torch", device="xpu",
                     window=(row, column, height, width))

mps_chip = rumi.read(path, header, framework="torch", device="mps",
                     window=(row, column, height, width))

cpu_decoded = rumi.read(path, header, framework="torch", device="mps",
                         decode_backend="cpu",
                         window=(row, column, height, width))
```

The header, byte ranges and copy plan stay on the CPU. Frames of 8 and 16 bit samples
compressed with `Planar(), openzl.Zigzag()` and then `Pfor()` or `Lanes()` decode on the
device, and so do the `uint16` frames of `Wavelet`. GeoZL lists
[every chain that does](https://asterisk.coop/geozl/api-gpu.html#routing). Other
frames use CPU staging before GeoZL writes the result to the selected GPU.
`decode_backend="cpu"` forces complete CPU decoding for all selected frames. It can be
faster on a GPU that shares the processor's memory, as Apple's and Intel's integrated
ones do. `"auto"` is the default.

NVIDIA reads run on a stream Rumi owns and may still be pending when they return.
Importing the tensor makes the framework's current stream wait for the read. The
memory returns to Rumi in that stream's order, so keep the stream alive while the
tensor lives.

AMD, Intel and Apple reads finish before they return. Dropping an Intel tensor waits
only for the `torch.xpu` stream that was current at the read. If another stream uses
the tensor, wait for that work before you drop it.

MPS reads require PyTorch 2.10 or newer. GPU frame planning follows `rumi.set_num_threads` or
`RUMI_NUM_THREADS`, set before the first read, and defaults to one thread per
process. R and Julia device arrays are not implemented yet.
