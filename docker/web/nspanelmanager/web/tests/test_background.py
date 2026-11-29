"""
The background image panels download for their LVGL interface.
"""

from django.urls import reverse

from web.background import LANDSCAPE_SIZE, PORTRAIT_SIZE
from web.settings_helper import get_nspanel_setting_with_default, set_nspanel_setting_value

from .harness import NSPMTestCase


WIDTH, HEIGHT = LANDSCAPE_SIZE


class BackgroundImageTests(NSPMTestCase):
    def url(self, panel_id=1):
        return reverse("download_background", kwargs={"panel_id": panel_id})

    def test_image_is_raw_rgb565_at_display_size(self):
        response = self.client.get(self.url())

        self.assertEqual(response.status_code, 200)
        self.assertEqual(response["Content-Type"], "application/octet-stream")
        self.assertEqual(len(response.content), WIDTH * HEIGHT * 2)
        self.assertTrue(response["ETag"].startswith('"'))

    def test_gradient_is_blue_and_gets_lighter(self):
        data = self.client.get(self.url()).content

        def pixel(x, y):
            value = data[(y * WIDTH + x) * 2] | (data[(y * WIDTH + x) * 2 + 1] << 8)
            return value >> 11, (value >> 5) & 0x3F, value & 0x1F  # r5, g6, b5

        top_left, bottom_right = pixel(0, 0), pixel(WIDTH - 1, HEIGHT - 1)
        self.assertGreater(bottom_right[2], top_left[2])
        self.assertGreater(bottom_right[2], bottom_right[0])

    def test_unchanged_image_is_not_sent_again(self):
        etag = self.client.get(self.url())["ETag"]

        response = self.client.get(self.url(), headers={"If-None-Match": etag})

        self.assertEqual(response.status_code, 304)
        self.assertEqual(response.content, b"")
        self.assertEqual(response["ETag"], etag)

    def test_stale_etag_gets_the_image(self):
        response = self.client.get(self.url(), headers={"If-None-Match": '"stale"'})

        self.assertEqual(response.status_code, 200)
        self.assertEqual(len(response.content), WIDTH * HEIGHT * 2)

    def test_vertical_us_panel_gets_a_portrait_image(self):
        panel = self.make_panel(self.make_room("Kitchen"), "US panel")
        set_nspanel_setting_value(panel.id, "is_us_panel", "True")
        set_nspanel_setting_value(panel.id, "us_panel_orientation", "vertical")

        response = self.client.get(self.url(panel.id))

        self.assertEqual(len(response.content), PORTRAIT_SIZE[0] * PORTRAIT_SIZE[1] * 2)

    def test_horizontal_us_panel_gets_the_landscape_image(self):
        panel = self.make_panel(self.make_room("Kitchen"), "US panel")
        set_nspanel_setting_value(panel.id, "is_us_panel", "True")
        set_nspanel_setting_value(panel.id, "us_panel_orientation", "horizontal")

        response = self.client.get(self.url(panel.id))

        self.assertEqual(len(response.content), WIDTH * HEIGHT * 2)


def image_file(color=(255, 0, 0), size=(800, 600), name="red.png"):
    from io import BytesIO

    from django.core.files.uploadedfile import SimpleUploadedFile
    from PIL import Image

    out = BytesIO()
    Image.new("RGB", size, color).save(out, "PNG")
    return SimpleUploadedFile(name, out.getvalue(), content_type="image/png")


def rgb565(data, x, y, width=WIDTH):
    value = data[(y * width + x) * 2] | (data[(y * width + x) * 2 + 1] << 8)
    return value >> 11, (value >> 5) & 0x3F, value & 0x1F  # r5, g6, b5


class BackgroundLibraryTests(NSPMTestCase):
    def setUp(self):
        super().setUp()
        import shutil
        import tempfile

        from django.test import override_settings

        data_dir = tempfile.mkdtemp(prefix="nspm-data-")
        self.addCleanup(shutil.rmtree, data_dir, ignore_errors=True)
        override = override_settings(DATA_DIR=data_dir)
        override.enable()
        self.addCleanup(override.disable)
        self.panel = self.make_panel(self.make_room("Kitchen"))

    def upload(self, **kwargs):
        return self.client.post(reverse("rest_backgrounds"), {"image": image_file(**kwargs)})

    def panel_background(self, **headers):
        return self.client.get(reverse("download_background", kwargs={"panel_id": self.panel.id}), **headers)

    def test_uploaded_image_is_listed_by_its_file_name(self):
        uploaded = self.upload().json()

        listed = self.client.get(reverse("rest_backgrounds")).json()["backgrounds"]

        self.assertEqual(listed, [uploaded])
        self.assertEqual(uploaded["name"], "red")

    def test_panel_gets_its_chosen_image(self):
        red = self.upload().json()
        set_nspanel_setting_value(self.panel.id, "background", red["value"])

        data = self.panel_background().content

        self.assertEqual(len(data), WIDTH * HEIGHT * 2)
        self.assertEqual(rgb565(data, 0, 0), (31, 0, 0))
        self.assertEqual(rgb565(data, WIDTH - 1, HEIGHT - 1), (31, 0, 0))

    def test_each_panel_has_its_own_background(self):
        red = self.upload().json()
        blue = self.upload(color=(0, 0, 255), name="blue.png").json()
        other = self.make_panel(self.make_room("Hall"), "Other", mac="11:22:33:44:55:66")
        set_nspanel_setting_value(self.panel.id, "background", red["value"])
        set_nspanel_setting_value(other.id, "background", blue["value"])

        other_data = self.client.get(reverse("download_background", kwargs={"panel_id": other.id})).content

        self.assertEqual(rgb565(self.panel_background().content, 10, 10), (31, 0, 0))
        self.assertEqual(rgb565(other_data, 10, 10), (0, 0, 31))

    def test_image_covers_the_screen_cropped_centred(self):
        from io import BytesIO

        from django.core.files.uploadedfile import SimpleUploadedFile
        from PIL import Image

        # A wide image: red left third, green middle, blue right third. Covering 454x320 crops the sides.
        image = Image.new("RGB", (1500, 300), (255, 0, 0))
        image.paste((0, 255, 0), (500, 0, 1000, 300))
        image.paste((0, 0, 255), (1000, 0, 1500, 300))
        out = BytesIO()
        image.save(out, "PNG")
        wide = self.client.post(reverse("rest_backgrounds"), {"image": SimpleUploadedFile("wide.png", out.getvalue())}).json()
        set_nspanel_setting_value(self.panel.id, "background", wide["value"])

        data = self.panel_background().content

        self.assertEqual(rgb565(data, 0, 0), (0, 63, 0))
        self.assertEqual(rgb565(data, WIDTH - 1, HEIGHT - 1), (0, 63, 0))

    def test_no_background(self):
        set_nspanel_setting_value(self.panel.id, "background", "none")

        self.assertEqual(self.panel_background().status_code, 404)

    def test_changed_background_gets_a_new_etag(self):
        etag = self.panel_background()["ETag"]
        red = self.upload().json()
        set_nspanel_setting_value(self.panel.id, "background", red["value"])

        response = self.panel_background(headers={"If-None-Match": etag})

        self.assertEqual(response.status_code, 200)
        self.assertNotEqual(response["ETag"], etag)

    def test_deleting_an_image_moves_its_panels_to_the_default(self):
        red = self.upload().json()
        set_nspanel_setting_value(self.panel.id, "background", red["value"])

        response = self.client.delete(reverse("rest_background", kwargs={"background_id": red["id"]}))

        self.assertEqual(response.status_code, 200)
        self.assertEqual(self.client.get(reverse("rest_backgrounds")).json()["backgrounds"], [])
        self.assertEqual(get_nspanel_setting_with_default(self.panel.id, "background", "unset"), "")
        self.assertEqual(self.panel_background().content, self.client.get(reverse("download_background", kwargs={"panel_id": 999})).content)
        self.assertManagerReloaded(times=1)

    def test_images_are_stored_with_the_users_data(self):
        import os

        from django.conf import settings

        self.upload()

        self.assertEqual(len(os.listdir(os.path.join(settings.DATA_DIR, "backgrounds"))), 1)

    def test_not_an_image_is_rejected(self):
        from django.core.files.uploadedfile import SimpleUploadedFile

        response = self.client.post(reverse("rest_backgrounds"), {"image": SimpleUploadedFile("notes.txt", b"not an image")})

        self.assertEqual(response.status_code, 400)
        self.assertEqual(self.client.get(reverse("rest_backgrounds")).json()["backgrounds"], [])

    def test_preview_is_a_png_in_the_orientation_asked_for(self):
        from io import BytesIO

        from PIL import Image

        red = self.upload().json()
        for orientation, size in (("landscape", LANDSCAPE_SIZE), ("portrait", PORTRAIT_SIZE)):
            for background in ("", "none", red["value"], "12345"):
                with self.subTest(orientation=orientation, background=background):
                    response = self.client.get(reverse("background_preview"), {"background": background, "orientation": orientation})
                    self.assertEqual(response["Content-Type"], "image/png")
                    self.assertEqual(Image.open(BytesIO(response.content)).size, size)

    def test_panel_settings_form_saves_the_chosen_background(self):
        from .test_panels import PANEL_FORM

        red = self.upload().json()
        form = PANEL_FORM | {"room_id": self.panel.room.id, "background": red["value"]}

        self.client.post(reverse("save_panel_settings", kwargs={"panel_id": self.panel.id}), form)

        self.assertEqual(get_nspanel_setting_with_default(self.panel.id, "background", ""), red["value"])
        self.assertEqual(rgb565(self.panel_background().content, 10, 10), (31, 0, 0))

    # Converted images are cached by image id and file name, so neither may point at another image.

    def test_each_upload_is_stored_under_its_own_file_name(self):
        from web.models import BackgroundImage

        red = self.upload().json()
        self.client.delete(reverse("rest_background", kwargs={"background_id": red["id"]}))
        blue = self.upload(color=(0, 0, 255), name="blue.png").json()

        self.assertNotEqual(blue["id"], red["id"])
        self.assertEqual(BackgroundImage.objects.count(), 1)
        self.assertNotEqual(BackgroundImage.objects.get(id=blue["id"]).image.name.rsplit("/", 1)[-1], "background.png")

    def test_a_reused_id_does_not_show_the_previous_image(self):
        # The id is reused when the database is reset or restored, and between tests.
        from web.models import BackgroundImage

        red = self.upload().json()
        set_nspanel_setting_value(self.panel.id, "background", red["value"])
        self.assertEqual(rgb565(self.panel_background().content, 10, 10), (31, 0, 0))
        BackgroundImage.objects.filter(id=red["id"]).delete()

        green = BackgroundImage(id=red["id"], name="green")
        from django.core.files.base import ContentFile

        green.image.save("background-reused.png", ContentFile(image_file(color=(0, 255, 0)).read()), save=True)

        self.assertEqual(rgb565(self.panel_background().content, 10, 10), (0, 63, 0))


class SampleBackgroundTests(NSPMTestCase):
    """The built-in sample wallpapers every manager offers."""

    def setUp(self):
        super().setUp()
        self.panel = self.make_panel(self.make_room("Kitchen"))

    def panel_background(self, **headers):
        return self.client.get(reverse("download_background", kwargs={"panel_id": self.panel.id}), **headers)

    def test_samples_are_listed_apart_from_the_library(self):
        from web.background import SAMPLES

        listed = self.client.get(reverse("rest_backgrounds")).json()

        self.assertEqual([sample["value"] for sample in listed["samples"]], ["sample:" + key for key in SAMPLES])
        self.assertTrue(all(sample["name"] for sample in listed["samples"]))
        self.assertEqual(listed["backgrounds"], [])

    def test_every_row_of_every_sample_is_one_colour(self):
        # What keeps redraws fast: the panel compresses runs of identical pixels.
        from web.background import SAMPLES, background_rgb565

        for key in SAMPLES:
            for width, height in (LANDSCAPE_SIZE, PORTRAIT_SIZE):
                with self.subTest(sample=key, size=(width, height)):
                    data = background_rgb565("sample:" + key, width, height)
                    self.assertEqual(len(data), width * height * 2)
                    for y in range(height):
                        row = data[y * width * 2 : (y + 1) * width * 2]
                        self.assertEqual(row, row[:2] * width, f"row {y} is not a single colour")

    def test_samples_are_distinct_and_not_the_default(self):
        from web.background import SAMPLES, background_rgb565, blue_gradient_rgb565

        images = {key: background_rgb565("sample:" + key, WIDTH, HEIGHT) for key in SAMPLES}

        self.assertEqual(len(set(images.values())), len(SAMPLES))
        self.assertNotIn(blue_gradient_rgb565(WIDTH, HEIGHT), images.values())

    def test_banded_samples_have_one_colour_per_band(self):
        from web.background import SAMPLES, background_rgb565

        for key, sample in SAMPLES.items():
            if not sample.bands:
                continue
            with self.subTest(sample=key):
                data = background_rgb565("sample:" + key, WIDTH, HEIGHT)
                row_colours = [data[y * WIDTH * 2 : y * WIDTH * 2 + 2] for y in range(HEIGHT)]
                changes = sum(1 for above, below in zip(row_colours, row_colours[1:]) if above != below)
                self.assertEqual(len(set(row_colours)), sample.bands)
                self.assertEqual(changes, sample.bands - 1)

    def test_samples_are_dark_enough_for_white_text(self):
        from web.background import SAMPLES, background_rgb565

        for key in SAMPLES:
            with self.subTest(sample=key):
                data = background_rgb565("sample:" + key, WIDTH, HEIGHT)
                for y in range(HEIGHT):
                    r5, g6, b5 = rgb565(data, 0, y)
                    luminance = 0.2126 * r5 / 31 + 0.7152 * g6 / 63 + 0.0722 * b5 / 31
                    self.assertLess(luminance, 0.5, f"row {y} is too light")

    def test_panel_gets_its_chosen_sample(self):
        from web.background import background_rgb565

        default_etag = self.panel_background()["ETag"]
        set_nspanel_setting_value(self.panel.id, "background", "sample:forest")

        response = self.panel_background(headers={"If-None-Match": default_etag})

        self.assertEqual(response.status_code, 200)
        self.assertEqual(response.content, background_rgb565("sample:forest", WIDTH, HEIGHT))
        self.assertNotEqual(response["ETag"], default_etag)

    def test_vertical_us_panel_gets_the_sample_in_portrait(self):
        set_nspanel_setting_value(self.panel.id, "is_us_panel", "True")
        set_nspanel_setting_value(self.panel.id, "us_panel_orientation", "vertical")
        set_nspanel_setting_value(self.panel.id, "background", "sample:dusk")

        self.assertEqual(len(self.panel_background().content), PORTRAIT_SIZE[0] * PORTRAIT_SIZE[1] * 2)

    def test_unknown_sample_shows_the_default(self):
        from web.background import blue_gradient_rgb565

        set_nspanel_setting_value(self.panel.id, "background", "sample:removed")

        self.assertEqual(self.panel_background().content, blue_gradient_rgb565(WIDTH, HEIGHT))

    def test_sample_preview_is_the_sample_in_the_orientation_asked_for(self):
        from io import BytesIO

        from PIL import Image

        for orientation, size in (("landscape", LANDSCAPE_SIZE), ("portrait", PORTRAIT_SIZE)):
            with self.subTest(orientation=orientation):
                sample = self.client.get(reverse("background_preview"), {"background": "sample:ember", "orientation": orientation})
                default = self.client.get(reverse("background_preview"), {"background": "", "orientation": orientation})
                self.assertEqual(sample["Content-Type"], "image/png")
                image = Image.open(BytesIO(sample.content))
                self.assertEqual(image.size, size)
                self.assertNotEqual(sample.content, default.content)
                # Ember is dark at the top and red towards the bottom.
                top, bottom = image.getpixel((0, 0)), image.getpixel((0, size[1] - 1))
                self.assertGreater(bottom[0], top[0])
                self.assertGreater(bottom[0], bottom[2])

    def test_panel_settings_form_saves_a_sample(self):
        from .test_panels import PANEL_FORM

        form = PANEL_FORM | {"room_id": self.panel.room.id, "background": "sample:ocean"}

        self.client.post(reverse("save_panel_settings", kwargs={"panel_id": self.panel.id}), form)

        self.assertEqual(get_nspanel_setting_with_default(self.panel.id, "background", ""), "sample:ocean")
