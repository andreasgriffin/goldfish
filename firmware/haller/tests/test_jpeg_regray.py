"""The camera's JPEG re-encoded for the Haller reading (src/haller/jpeg_regray.c): a color JPEG as the OV5640 makes
it (YCbCr 4:2:2 or 4:2:0, no restart markers) becomes, in one pass, the gray JPEG of the same luma with a restart
marker per row of blocks, byte for byte the JPEG that src/haller/jpeg_gray.c makes from the luma decoded whole. The
work block is wiped; a result that doesn't fit gives 0."""
import ctypes
import io
import subprocess
from pathlib import Path

import pytest

np = pytest.importorskip("numpy")
Image = pytest.importorskip("PIL.Image")

SRC = Path(__file__).resolve().parent.parent.parent / "src" / "haller"
W, H = 480, 360


@pytest.fixture(scope="module")
def lib(tmp_path_factory):
    out = tmp_path_factory.mktemp("jpeg_regray")
    glue = out / "glue.c"
    glue.write_text(
        '#include "jpeg_regray.h"\n'
        "static jpeg_rows J;\n"
        "int jr_open(const uint8_t *p, size_t n) { return jpeg_rows_open(&J, p, n); }\n"
        "int jr_read(int y0, int y1, uint8_t *out) { return jpeg_rows_read(&J, y0, y1, out); }\n"
        "int jr_indexed(void) { return J.indexed; }\n"
        "size_t gray(const uint8_t *p, int w, int h, int q, uint8_t *out, size_t cap) {\n"
        "  return jpeg_gray_encode(p, w, h, w, q, out, cap); }\n"
        "size_t camera(const uint8_t *p, int w, int h, int q, uint8_t *out, size_t cap) {\n"
        "  return jpeg_camera_encode(p, w, h, w, q, out, cap); }\n"
        "size_t work_bytes(int w) { return jpeg_regray_work_bytes(w); }\n"
        "size_t regray(const uint8_t *s, size_t n, int q, uint8_t *out, size_t cap, void *work, size_t wn,\n"
        "  size_t *used) { jpeg_regray_use u; size_t r = jpeg_regray(s, n, q, out, cap, work, wn, &u);\n"
        "  *used = u.total; return r; }\n")
    so = out / "librg.so"
    subprocess.run(["gcc", "-O2", "-shared", "-fPIC", f"-I{SRC}", "-o", str(so), str(glue),
                    *(str(SRC / f) for f in ("jpeg_regray.c", "jpeg_gray.c", "jpeg_rows.c", "tjpgd/tjpgd.c")),
                    "-lm"], check=True)
    so_lib = ctypes.CDLL(str(so))
    P, I, Z = ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t
    for f, args in (("gray", [P, I, I, I, P, Z]), ("camera", [P, I, I, I, P, Z]), ("work_bytes", [I]),
                    ("regray", [ctypes.c_char_p, Z, I, P, Z, P, Z, P]), ("jr_open", [ctypes.c_char_p, Z])):
        getattr(so_lib, f).restype = Z if f != "jr_open" else I
        getattr(so_lib, f).argtypes = args
    return so_lib


def color_picture():
    rng = np.random.default_rng(5)
    a = np.zeros((H, W, 3), np.uint8)
    a[...] = (np.add.outer(np.arange(H), np.arange(W)) // 3 % 200 + 30)[..., None]
    a[60:300, 40:440] = rng.integers(0, 255, (240, 400, 3))
    a[:, :, 2] //= 2   # a tint
    return a


def luma(lib, data):
    assert lib.jr_open(data, len(data)) == 0
    out = np.zeros((H, W), np.uint8)
    assert lib.jr_read(0, H, out.ctypes.data_as(ctypes.c_void_p)) == 0
    return out


def regray(lib, data, q, cap=200_000, work_n=None):
    out = ctypes.create_string_buffer(cap)
    work_n = work_n if work_n is not None else lib.work_bytes(W)
    work = (ctypes.c_uint64 * ((work_n + 7) // 8))()
    for i in range(len(work)):
        work[i] = 0x0123456789ABCDEF
    used = ctypes.c_size_t()
    n = lib.regray(data, len(data), q, ctypes.addressof(out), cap, ctypes.addressof(work), work_n,
                   ctypes.addressof(used))
    assert not any(work), "work not wiped"
    return out.raw[:n], used.value


@pytest.mark.parametrize("subsampling", [1, 2])   # 4:2:2, 4:2:0
@pytest.mark.parametrize("camera_quality", [80, 95])
def test_one_pass_equals_decode_then_encode(lib, subsampling, camera_quality):
    buf = io.BytesIO()
    Image.fromarray(color_picture()).save(buf, "JPEG", quality=camera_quality, subsampling=subsampling)
    cam = buf.getvalue()
    assert lib.jr_open(cam, len(cam)) == 0 and lib.jr_indexed() == 0
    y = luma(lib, cam)
    for q in (90, 80):
        ref = ctypes.create_string_buffer(200_000)
        n = lib.gray(y.ctypes.data_as(ctypes.c_void_p), W, H, q, ctypes.addressof(ref), 200_000)
        got, used = regray(lib, cam, q)
        assert n and got == ref.raw[:n]
        assert used <= lib.work_bytes(W)
        assert lib.jr_open(got, len(got)) == 0 and lib.jr_indexed() == 1
        assert np.abs(luma(lib, got).astype(int) - y).mean() < 6   # a noisy test picture: far more detail than a page


def test_camera_encoder_is_a_422_jpeg(lib):
    gray = color_picture()[..., 0].copy()
    out = ctypes.create_string_buffer(200_000)
    n = lib.camera(gray.ctypes.data_as(ctypes.c_void_p), W, H, 95, ctypes.addressof(out), 200_000)
    im = Image.open(io.BytesIO(out.raw[:n]))
    assert im.mode == "YCbCr" or im.mode == "RGB"
    assert im.layer[0][1:3] == (2, 1)   # Y sampled 2x1
    assert np.abs(np.asarray(im.convert("L")).astype(int) - gray).mean() < 2


def test_too_small(lib):
    buf = io.BytesIO()
    Image.fromarray(color_picture()).save(buf, "JPEG", quality=90, subsampling=1)
    cam = buf.getvalue()
    assert regray(lib, cam, 90, cap=1000)[0] == b""
    assert regray(lib, cam, 90, work_n=1024)[0] == b""
    assert regray(lib, cam[: len(cam) // 2], 90)[0] == b""
