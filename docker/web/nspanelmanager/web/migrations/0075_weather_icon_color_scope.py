from django.db import migrations


def on_off_to_scope(apps, schema_editor):
    """weather_icon_color was briefly on/off ("True"/"False"); it is now "none", "current" or "all"."""
    Settings = apps.get_model("web", "Settings")
    Settings.objects.filter(name="weather_icon_color", value="True").update(value="all")
    Settings.objects.filter(name="weather_icon_color", value="False").update(value="none")


class Migration(migrations.Migration):

    dependencies = [
        ("web", "0074_background_image"),
    ]

    operations = [
        migrations.RunPython(on_off_to_scope, migrations.RunPython.noop),
    ]
