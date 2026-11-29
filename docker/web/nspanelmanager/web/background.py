"""
Background image for the panels' LVGL interface.

The panel downloads it from /download_background/<panel_id> at start and
whenever its config is reloaded. The image is sent in the panel's own pixel
format, so the panel needs no image decoder: raw RGB565, little endian, at the
size of the panel's display, row by row: 454x320, or 320x480 for a US panel
mounted vertically. The ETag lets the panel skip the download when its stored
image is current (it sends the ETag back in If-None-Match). 404 means no
background, so the panel removes its stored image.

Each panel shows the background chosen in its "background" setting:
  ""           the default, a generated blue gradient
  "none"       no background
  "sample:<key>" a built-in sample wallpaper (SAMPLES below), generated like the default
  "<id>"       an image from the background library (BackgroundImage), scaled to
               cover the screen and cropped to it, centred
A library image that has been deleted, or a sample that no longer exists, shows the default.

The library: images are uploaded with POST /rest/backgrounds, listed with GET
/rest/backgrounds (which also lists the samples) and deleted with DELETE
/rest/backgrounds/<id>. The web
interface previews a background, as the panel shows it, with
/background_preview?background=<setting>&orientation=landscape|portrait.
"""

import hashlib
import io
import uuid
from dataclasses import dataclass
from functools import lru_cache

from django.core.files.base import ContentFile
from django.http import HttpResponse, JsonResponse

from web.models import BackgroundImage, NSPanelSettings
from web.settings_helper import get_nspanel_setting_with_default

LANDSCAPE_SIZE = (454, 320)  # EU panels, and US panels mounted horizontally
PORTRAIT_SIZE = (320, 480)  # US panels mounted vertically

DEFAULT = ""
NONE = "none"
SETTING = "background"  # The panel setting holding the chosen background

MAX_UPLOAD_BYTES = 20 * 1024 * 1024
STORED_MAX_SIZE = 1280  # Library images are stored at most this big on their longest side

# Gradient from the top to the bottom of the screen. Every row is one color: the panel
# compresses each row it sends to the display, and a row of one color costs almost nothing,
# which keeps full screen redraws fast.
GRADIENT_TOP = (8, 22, 52)
GRADIENT_BOTTOM = (34, 104, 196)

# Ordered dither between rows, so the gradient does not show bands in RGB565's 5 and 6 bit
# channels. Dithering within a row would break up the rows the panel compresses.
_ROW_DITHER = (0, 2, 1, 3)

# Ordered (Bayer) dither for photos, which have no single colour rows to keep anyway.
_BAYER_4X4 = (0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5)


def _to_rgb565(r: float, g: float, b: float, threshold: float) -> int:
    # threshold is 0..1. Adding it before truncating to the channel's step spreads
    # the rounding error over neighbouring pixels.
    r5 = min(31, int(r / 8 + threshold))
    g6 = min(63, int(g / 4 + threshold))
    b5 = min(31, int(b / 8 + threshold))
    return (r5 << 11) | (g6 << 5) | b5


def display_size(panel_id) -> tuple[int, int]:
    # Matches the display orientation the MQTTManager sends the panel in its config.
    is_us_panel = get_nspanel_setting_with_default(panel_id, "is_us_panel", "False") == "True"
    orientation = get_nspanel_setting_with_default(panel_id, "us_panel_orientation", "vertical")
    if is_us_panel and orientation not in ("horizontal", "horizontal_mirrored"):
        return PORTRAIT_SIZE
    return LANDSCAPE_SIZE


@dataclass(frozen=True)
class Sample:
    """
    A generated wallpaper. Its colour depends only on the row, never on the column, so every row
    is a single colour: the panel compresses each run of identical pixels it sends to the display,
    which makes such a background almost free to redraw (see the warning in edit_nspanel.html).

    stops: (position, (r, g, b)) from the top (0.0) to the bottom (1.0) of the screen.
    bands: 0 for a smooth gradient, otherwise the number of solid bands the stops are split into.
    """

    name: str
    stops: tuple
    bands: int = 0

    def row_color(self, y: int, height: int) -> tuple:
        t = y / (height - 1)
        if self.bands:
            # Each band takes the colour at its position, the first and last band the end stops.
            t = min(self.bands - 1, int(t * self.bands)) / (self.bands - 1)
        for (start, start_color), (end, end_color) in zip(self.stops, self.stops[1:]):
            if t <= end:
                f = (t - start) / (end - start)
                return tuple(a + (b - a) * f for a, b in zip(start_color, end_color))
        return self.stops[-1][1]


_DEFAULT_GRADIENT = Sample("Default (blue gradient)", ((0.0, GRADIENT_TOP), (1.0, GRADIENT_BOTTOM)))

SAMPLE_PREFIX = "sample:"

# The built-in sample wallpapers, offered in every manager. All are dark enough for the panel's
# white text and icons. The keys are stored in panel settings: rename or remove one and panels
# using it fall back to the default.
SAMPLES = {
    "midnight": Sample("Midnight", ((0.0, (4, 6, 18)), (1.0, (26, 32, 78)))),
    "ocean": Sample("Ocean", ((0.0, (6, 52, 70)), (1.0, (4, 12, 36)))),
    "forest": Sample("Forest", ((0.0, (4, 18, 12)), (1.0, (24, 88, 60)))),
    "aurora": Sample("Aurora", ((0.0, (6, 10, 30)), (0.45, (10, 72, 84)), (0.6, (28, 108, 78)), (1.0, (6, 10, 30)))),
    "dusk": Sample("Dusk", ((0.0, (18, 10, 44)), (0.55, (88, 34, 86)), (1.0, (184, 84, 58)))),
    "ember": Sample("Ember", ((0.0, (10, 6, 6)), (1.0, (112, 34, 16)))),
    "graphite": Sample("Graphite", ((0.0, (16, 18, 22)), (1.0, (54, 58, 66)))),
    "slate_bands": Sample("Slate bands", ((0.0, (14, 20, 34)), (1.0, (58, 80, 110))), bands=6),
    "sunset_bands": Sample("Sunset bands", ((0.0, (26, 14, 50)), (0.5, (110, 40, 80)), (1.0, (196, 96, 56))), bands=5),
}


def _sample(choice: str):
    """The Sample a background setting chooses, or None."""
    if not choice.startswith(SAMPLE_PREFIX):
        return None
    return SAMPLES.get(choice[len(SAMPLE_PREFIX) :])


@lru_cache(maxsize=16)
def _sample_rgb565(sample: Sample, width: int, height: int) -> bytes:
    rows = []
    for y in range(height):
        # Gradients get an ordered dither between rows, so they do not show steps in RGB565's 5 and
        # 6 bit channels. Solid bands are rounded instead: dithering them would alternate their rows.
        threshold = 0.5 if sample.bands else (_ROW_DITHER[y % 4] + 0.5) / 4
        pixel = _to_rgb565(*sample.row_color(y, height), threshold)
        rows.append(pixel.to_bytes(2, "little") * width)
    return b"".join(rows)


def blue_gradient_rgb565(width: int, height: int) -> bytes:
    return _sample_rgb565(_DEFAULT_GRADIENT, width, height)


def _library_image(choice: str):
    """The BackgroundImage a background setting chooses, or None."""
    if not choice.isdigit():
        return None
    return BackgroundImage.objects.filter(id=int(choice)).first()


def _cover(image, width: int, height: int):
    """The image scaled to cover width x height and cropped to it, centred: as the panel shows it."""
    from PIL import ImageOps

    return ImageOps.fit(image.convert("RGB"), (width, height), centering=(0.5, 0.5))


def _open_library_image(background: BackgroundImage):
    from PIL import Image

    with background.image.open("rb") as file:
        image = Image.open(io.BytesIO(file.read()))
        image.load()
    return image


@lru_cache(maxsize=8)
def _library_rgb565(image_id: int, image_name: str, width: int, height: int) -> bytes:
    # image_name is in the cache key so that a replaced file is converted again.
    pixels = _cover(_open_library_image(BackgroundImage.objects.get(id=image_id)), width, height).tobytes()
    out = bytearray(width * height * 2)
    i = 0
    for y in range(height):
        thresholds = [(_BAYER_4X4[(y & 3) * 4 + x] + 0.5) / 16 for x in range(4)]
        for x in range(width):
            value = _to_rgb565(pixels[i * 3], pixels[i * 3 + 1], pixels[i * 3 + 2], thresholds[x & 3])
            out[i * 2] = value & 0xFF
            out[i * 2 + 1] = value >> 8
            i += 1
    return bytes(out)


def background_rgb565(choice: str, width: int, height: int):
    """The background a setting chooses, as the panel gets it, or None for no background."""
    if choice == NONE:
        return None
    sample = _sample(choice)
    if sample is not None:
        return _sample_rgb565(sample, width, height)
    background = _library_image(choice)
    if background is not None:
        return _library_rgb565(background.id, background.image.name, width, height)
    return blue_gradient_rgb565(width, height)


@lru_cache(maxsize=8)
def _etag(data: bytes) -> str:
    return '"' + hashlib.sha1(data).hexdigest() + '"'


def download_background(request, panel_id):
    data = background_rgb565(get_nspanel_setting_with_default(panel_id, SETTING, DEFAULT), *display_size(panel_id))
    if data is None:
        return HttpResponse(status=404)
    etag = _etag(data)
    if request.headers.get("If-None-Match") == etag:
        response = HttpResponse(status=304)
    else:
        response = HttpResponse(data, content_type="application/octet-stream")
    response["ETag"] = etag
    return response


@lru_cache(maxsize=32)
def _preview_png(choice: str, image_name: str, width: int, height: int) -> bytes:
    # image_name is in the cache key so that a replaced file is previewed again.
    from PIL import Image

    if choice == NONE:
        image = Image.new("RGB", (width, height), (0, 0, 0))
    elif image_name:
        image = _cover(_open_library_image(_library_image(choice)), width, height)
    else:
        sample = _sample(choice) or _DEFAULT_GRADIENT
        image = Image.new("RGB", (width, height))
        for y in range(height):
            image.paste(tuple(round(c) for c in sample.row_color(y, height)), (0, y, width, y + 1))
    out = io.BytesIO()
    image.save(out, "PNG", optimize=True)
    return out.getvalue()


def background_preview(request):
    """GET ?background=<setting>&orientation=landscape|portrait: a PNG of the background as a panel shows it."""
    choice = request.GET.get("background", DEFAULT)
    width, height = PORTRAIT_SIZE if request.GET.get("orientation") == "portrait" else LANDSCAPE_SIZE
    background = _library_image(choice)
    if choice not in (DEFAULT, NONE) and background is None and _sample(choice) is None:
        choice = DEFAULT  # Not in the library (deleted) and not a sample: panels show the default
    return HttpResponse(_preview_png(choice, background.image.name if background else "", width, height), content_type="image/png")


def _representation(background: BackgroundImage) -> dict:
    return {"id": background.id, "name": background.name, "value": str(background.id)}


def _store_upload(name: str, upload) -> BackgroundImage:
    """Check an uploaded image and add it to the library as a PNG. ValueError if it is not an image."""
    from PIL import Image, ImageOps, UnidentifiedImageError

    if upload.size > MAX_UPLOAD_BYTES:
        raise ValueError(f"The image is too large, at most {MAX_UPLOAD_BYTES // (1024 * 1024)} MB.")
    try:
        image = Image.open(upload)
        image.load()
    except (UnidentifiedImageError, OSError) as ex:
        raise ValueError("The file is not an image that can be read (PNG, JPEG, WebP, ...).") from ex
    image = ImageOps.exif_transpose(image).convert("RGB")  # Photos taken upright are stored upright
    image.thumbnail((STORED_MAX_SIZE, STORED_MAX_SIZE))
    out = io.BytesIO()
    image.save(out, "PNG", optimize=True)
    background = BackgroundImage(name=name[:100] or "Background")
    # A name no other image has had: the converted and preview images are cached by file name, and the
    # storage would otherwise reuse "background.png" once an earlier image with that name is deleted.
    background.image.save(f"{uuid.uuid4().hex}.png", ContentFile(out.getvalue()), save=True)
    return background


def backgrounds(request):
    """GET: the built-in samples and the background library. POST (multipart: "image", optionally "name"): add an image to the library."""
    if request.method == "GET":
        return JsonResponse(
            {
                "samples": [{"value": SAMPLE_PREFIX + key, "name": sample.name} for key, sample in SAMPLES.items()],
                "backgrounds": [_representation(background) for background in BackgroundImage.objects.order_by("uploaded_at")],
            }
        )
    if request.method == "POST":
        upload = request.FILES.get("image")
        if upload is None:
            return JsonResponse({"status": "error", "message": "No image uploaded."}, status=400)
        name = request.POST.get("name") or upload.name.rsplit(".", 1)[0]
        try:
            return JsonResponse(_representation(_store_upload(name, upload)))
        except ValueError as ex:
            return JsonResponse({"status": "error", "message": str(ex)}, status=400)
    return JsonResponse({"status": "error", "error": "Unsupported method"}, status=405)


def background(request, background_id):
    """DELETE: remove an image from the library. Panels that showed it get the default."""
    if request.method != "DELETE":
        return JsonResponse({"status": "error", "error": "Unsupported method"}, status=405)
    background = BackgroundImage.objects.filter(id=background_id).first()
    if background is None:
        return JsonResponse({"status": "error", "message": "No such background."}, status=404)

    from .apps import send_mqttmanager_reload_command

    in_use = NSPanelSettings.objects.filter(name=SETTING, value=str(background.id))
    panels_affected = in_use.exists()
    in_use.update(value=DEFAULT)
    background.image.delete(save=False)
    background.delete()
    if panels_affected:
        send_mqttmanager_reload_command()  # So those panels download their new background
    return JsonResponse({"status": "ok"})
