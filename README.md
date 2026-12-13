# fpp-brightness

Support for dynamically changing the brightness of channel data during a running show



Channels can be left out of the adjustment by channel range (Exclude Ranges) or by
model name (Excluded Models), for channels that are not light levels, such as a
moving head's pan and tilt (dimming those moves the head). Model names and `*`/`?`
wildcards are matched against the FPP's Pixel Overlay Models (uploaded from xLights
FPP Connect) when fppd starts and whenever the list changes; case does not matter
and a space matches an underscore. Upload Models again after changing the layout
in xLights, or the old channels stay excluded. Groups and submodels are not
matched. Each FPP keeps its own exclusions.

## FPP commands

| Command | Arguments | What it does |
| --- | --- | --- |
| `Brightness` | brightness 0-200 | Set the brightness (100 = unchanged) |
| `Brightness Adjust` | -100 to 100 | Raise or lower the brightness by that much |
| `Brightness Fade` | brightness, seconds | Fade to a brightness over a duration |
| `Brightness Exclude Set` | channels | Replace the excluded channel ranges. Blank clears them |
| `Brightness Exclude Add` | channels | Stop applying brightness to these channels |
| `Brightness Exclude Remove` | channels | Apply brightness to these channels again |

Channels are 1-based and comma separated, for example `1-512,1000,2000-2099`.

The exclude commands change the Exclude Ranges, not the Excluded Models. They take
effect on the next frame and save the new list as the plugin page's Exclude Ranges
setting, so it survives an fppd restart.
