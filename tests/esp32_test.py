# Test of the jpeg module on real hardware. It creates its own test images, no files are needed:
#   mpremote run tests/esp32_test.py
import gc
import os
import jpeg

failed = 0


def test(f):
    global failed
    gc.collect()
    try:
        f()
        print("ok    ", f.__name__)
    except Exception as e:
        failed += 1
        print("FAILED", f.__name__, repr(e))
    return f


def raises(exc, f, *args, **kwargs):
    try:
        f(*args, **kwargs)
    except exc:
        return
    raise AssertionError("%s not raised" % exc.__name__)


def gradient(w, h):
    # RGB888 picture: red grows to the right, green to the bottom
    row = bytearray(b"\x00\x00\x80" * w)
    for x in range(w):
        row[3 * x] = 255 * x // w
    out = bytearray(w * h * 3)
    for y in range(h):
        for i in range(1, 3 * w, 3):
            row[i] = 255 * y // h
        out[y * w * 3 : (y + 1) * w * 3] = row
    return out


def encode(w, h, data=None, pixel_format="RGB888", **kwargs):
    with jpeg.Encoder(width=w, height=h, pixel_format=pixel_format, **kwargs) as e:
        return e.encode(data or gradient(w, h))


def check_picture(rgb, src):
    assert len(rgb) == len(src), (len(rgb), len(src))
    diff = max(abs(rgb[i] - src[i]) for i in range(0, len(src), 97))
    assert diff < 24, "pixel difference %d" % diff


SRC = gradient(160, 120)
IMG = encode(160, 120, SRC)
IMG2 = encode(96, 64)


@test
def roundtrip():
    check_picture(jpeg.Decoder().decode(IMG), SRC)


@test
def odd_size():
    src = gradient(100, 75)
    check_picture(jpeg.Decoder().decode(encode(100, 75, src)), src)


@test
def pixel_formats():
    for f, bpp in (("RGB888", 3), ("RGB565_BE", 2), ("RGB565_LE", 2), ("CbYCrY", 2)):
        d = jpeg.Decoder(pixel_format=f)
        assert len(d.decode(IMG)) == 160 * 120 * bpp
        # the encoder accepts what the decoder returns
        check_picture(jpeg.Decoder().decode(encode(160, 120, d.decode(IMG), f)), SRC)


@test
def blocks():
    # The height is no multiple of 16, so the last block is smaller
    full = jpeg.Decoder(return_bytes=True).decode(IMG)
    d = jpeg.Decoder(block=True)
    assert d.get_img_info(IMG) == [160, 120, 8, 16], d.get_img_info(IMG)
    for _ in range(2):  # starts again after the last block
        parts = [bytes(d.decode(IMG)) for _ in range(8)]
        assert len(parts[0]) == 160 * 16 * 3 and len(parts[-1]) == 160 * 8 * 3
        assert b"".join(parts) == full


@test
def new_image_between_blocks():
    d = jpeg.Decoder(block=True, return_bytes=True)
    first = d.decode(IMG2)
    d.decode(IMG)
    d.decode(IMG)
    assert d.decode(IMG2) == first


@test
def decode_into():
    full = jpeg.Decoder(return_bytes=True).decode(IMG)
    size = len(full)
    for block in (False, True):
        d = jpeg.Decoder(block=block)
        fb = bytearray(size)
        assert d.decode_into(IMG, fb) is True
        assert fb == full
        raises(ValueError, d.decode_into, IMG, bytearray(size - 1))
        raises(ValueError, d.decode_into, IMG, fb, blocks=-1)
        # nothing is written behind the image
        fb = bytearray(b"\xa5" * (size + 256))
        assert d.decode_into(IMG, fb) is True
        assert fb[size:] == b"\xa5" * 256
    fb = bytearray(size)
    steps = [d.decode_into(IMG, fb, blocks=3) for _ in range(3)]
    assert steps == [False, False, True] and fb == full


@test
def changed_buffer():
    # Same buffer and length, but a new picture: the header must be parsed again
    other = encode(64, 64)
    buf = bytearray(max(len(IMG2), len(other)))
    d = jpeg.Decoder()
    buf[: len(IMG2)] = IMG2
    assert d.get_img_info(buf) == [96, 64]
    buf[: len(other)] = other
    assert len(d.decode(buf)) == 64 * 64 * 3


@test
def rotate_scale_clip():
    big = encode(320, 240)
    assert jpeg.Decoder(rotation=90).get_img_info(big) == [240, 320]
    for kw in ({"scale_width": 160, "scale_height": 120}, {"clipper_width": 160, "clipper_height": 120}):
        d = jpeg.Decoder(**kw)
        assert d.get_img_info(big) == [160, 120]
        assert len(d.decode(big)) == 160 * 120 * 3


@test
def invalid_input():
    d = jpeg.Decoder()
    for _ in range(2):
        for bad in (b"", b"no jpeg", IMG[:300], IMG[: len(IMG) // 2]):
            raises(ValueError, d.decode, bad)
        assert len(d.decode(IMG)) == len(SRC)


@test
def invalid_arguments():
    raises(ValueError, jpeg.Decoder, rotation=45)
    raises(ValueError, jpeg.Decoder, pixel_format="RGB")
    raises(ValueError, jpeg.Decoder, scale_width=65536 + 160, scale_height=120)
    raises(ValueError, jpeg.Decoder, block=True, rotation=90)
    for kw in ({"quality": 0}, {"quality": 101}, {"rotation": 45}, {"width": 0}, {"width": -8}, {"width": 65536 + 64}):
        args = {"width": 64, "height": 64, "pixel_format": "RGB888"}
        args.update(kw)
        raises(ValueError, jpeg.Encoder, **args)
    raises(ValueError, encode, 64, 64, bytes(64 * 64 * 3 - 1))


@test
def close():
    with jpeg.Decoder() as d:
        d.decode(IMG)
    raises(ValueError, d.decode, IMG)
    raises(ValueError, d.decode_into, IMG, bytearray(len(SRC)))
    with jpeg.Encoder(width=160, height=120, pixel_format="RGB888") as e:
        e.encode(SRC)
    raises(ValueError, e.encode, SRC)
    d.__del__()
    e.__del__()


@test
def encoder_small_and_noisy():
    # These are larger than one byte per pixel, which once was the size of the output buffer
    for size in (8, 16, 24):
        assert encode(size, size)[-2:] == b"\xff\xd9"
    noise = os.urandom(160 * 120 * 3)
    for quality in (100, 90, 50):
        img = encode(160, 120, noise, quality=quality)
        assert img[-2:] == b"\xff\xd9"
        assert len(jpeg.Decoder().decode(img)) == len(noise)
    assert len(encode(160, 120, noise, quality=100)) > 160 * 120


@test
def no_leak():
    try:
        from esp32 import HEAP_DATA, idf_heap_info
    except ImportError:
        return

    def free():
        gc.collect()
        return sum(h[1] for h in idf_heap_info(HEAP_DATA))

    def run():
        for _ in range(20):
            with jpeg.Decoder(pixel_format="RGB565_LE") as d:
                d.decode(IMG2)
            encode(96, 64, bytes(96 * 64 * 3))
            raises(ValueError, jpeg.Decoder().decode, b"")

    run()
    before = free()
    run()
    lost = before - free()
    assert lost < 2048, "%d bytes lost" % lost


print("JPEG driver", jpeg.version())
print("%d test(s) failed" % failed if failed else "All tests passed")
if failed:
    raise SystemExit(1)
