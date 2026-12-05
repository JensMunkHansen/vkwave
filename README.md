# vkwave

Async GPU rendering engine. Project just started.

![vkwave](vkwave.png)

Rendered on an RTX 4060.
iv1, ev5, 2vs

## Frames in flight

What may overlap between consecutive frames and what may not. The timings are
schematic; the structure is that of the render graph.

![Frames in flight](images/frames_in_flight.png)

![Legend](images/frames_in_flight_legend.png)

Both figures are drawn by `scripts/frames_in_flight.py`.
