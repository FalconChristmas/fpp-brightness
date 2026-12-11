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
