#!/usr/bin/env python3
"""Draw which stages of consecutive frames may overlap and which may not.

The timings are schematic. The structure is that of the render graph:
RenderGraph::render_frame, SubmissionGroup::begin_frame / submit,
FrameResourcePool, Scene::switch_model / switch_ibl / rebuild_pipeline.

Writes images/frames_in_flight.png (the diagram) and
images/frames_in_flight_legend.png (its legend, to be placed below it).
"""
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle

# Okabe-Ito colours
ONCE = "#BBBBBB"
CPU = "#E69F00"
GPU = "#009E73"
ORDERED = "#0072B2"
STOP = "#D55E00"
BAND = "#F4F4F4"

BAR = 0.64  # bar height, rows are 1 apart
IN_FLIGHT = 4  # sets of frame resources

# Schematic durations
T_CPU = 1.0
T_SCENE, T_GLASS, T_TONE, T_SHOW = 2.2, 1.2, 0.9, 0.6


def box(ax, x0, x1, row, colour, label, text="black", size=8.5, **kw):
    ax.add_patch(Rectangle((x0, row - BAR / 2), x1 - x0, BAR, facecolor=colour,
                           edgecolor="black", linewidth=0.8, zorder=3, **kw))
    ax.text((x0 + x1) / 2, row, label, ha="center", va="center",
            fontsize=size, color=text, zorder=4, linespacing=1.05)


def save(fig, name):
    out = Path(__file__).resolve().parent.parent / "images" / name
    out.parent.mkdir(exist_ok=True)
    fig.savefig(out, dpi=150, bbox_inches="tight", facecolor="white")
    plt.close(fig)
    print(out)


def draw_frames():
    fig, ax = plt.subplots(figsize=(15.5, 6.6))
    n_frames = IN_FLIGHT + 1
    x_min, x_max = -1.9, 13.1

    for row in range(1, n_frames + 1):
        if row % 2 == 0:
            ax.add_patch(Rectangle((x_min, row - 0.5), x_max - x_min, 1.0,
                                   facecolor=BAND, edgecolor="none", zorder=0))

    # Row 0: once, before any frame (not on the time axis of the frames)
    once = ["Create device\nand window",
            "Compile shaders,\nbuild pipelines",
            "Load scene:\nmeshes, textures, materials",
            "Precompute\nenvironment lighting",
            "Allocate frame resources:\none set per frame in flight"]
    w = 12.95 / len(once)
    for i, label in enumerate(once):
        x0 = i * w
        box(ax, x0 + 0.04, x0 + w - 0.04, 0, ONCE, label)
    ax.text(-0.15, 0, "Once, before\nany frame", ha="right", va="center",
            fontsize=10, fontweight="bold")
    ax.plot([x_min, x_max], [0.5, 0.5], color="black", linewidth=0.8)

    # Frame rows
    done = {}  # frame -> time its resources are free again
    cpu_free = 0.0
    for k in range(n_frames):
        row = k + 1
        start = cpu_free
        if k >= IN_FLIGHT:
            free = done[k - IN_FLIGHT]
            ax.add_patch(Rectangle((start, row - BAR / 2), free - start, BAR,
                                   facecolor="white", edgecolor=STOP, hatch="///",
                                   linewidth=0.8, zorder=3))
            ax.text((start + free) / 2, row, "Wait", ha="center", va="center",
                    fontsize=8.5, zorder=4,
                    bbox=dict(facecolor="white", edgecolor="none", pad=1.5))
            ax.plot([free, free], [k - IN_FLIGHT + 1 + BAR / 2, row - BAR / 2],
                    color="black", linestyle=(0, (4, 3)), linewidth=1.0, zorder=1)
            start = free
        t = start
        box(ax, t, t + T_CPU, row, CPU, "Update,\nrecord,\nsubmit", size=7.5)
        t += T_CPU
        if k > 0:
            ax.plot([cpu_free, cpu_free], [row - 1 + BAR / 2, row - BAR / 2],
                    color="#555555", linestyle=":", linewidth=1.2, zorder=2)
        cpu_free = t
        box(ax, t, t + T_SCENE, row, GPU, "Draw scene", text="white")
        t += T_SCENE
        box(ax, t, t + T_GLASS, row, GPU, "Draw glass", text="white")
        t += T_GLASS
        box(ax, t, t + T_TONE, row, GPU, "Tone-map,\nUI", text="white", size=7.5)
        t += T_TONE
        done[k] = t
        box(ax, t, t + T_SHOW, row, ORDERED, "Show", text="white", size=7.5)
        label = f"Frame {k}"
        if k >= IN_FLIGHT:
            label += f"\n(the resources\nof frame {k - IN_FLIGHT})"
        ax.text(-0.15, row, label, ha="right", va="center", fontsize=10,
                fontweight="bold", linespacing=1.0)

    # Stop: everything in flight finishes first
    x0, x1 = 11.35, 12.95
    ax.add_patch(Rectangle((x0, 1 - BAR / 2), x1 - x0, n_frames - 1 + BAR,
                           facecolor=STOP, edgecolor="black", linewidth=0.8, zorder=3))
    ax.text((x0 + x1) / 2, (n_frames + 1) / 2,
            "Window resized,\nnew scene,\nnew lighting,\nother anti-aliasing:\n\n"
            "wait for every\nframe in flight,\nrebuild,\nstart again",
            ha="center", va="center", fontsize=8.5, color="white", zorder=4)

    ax.set_xlim(x_min, x_max)
    ax.set_ylim(n_frames + 0.5, -0.5)
    ax.set_yticks([])
    ax.set_xticks([])
    for side in ("top", "right", "left", "bottom"):
        ax.spines[side].set_visible(False)
    ax.annotate("", xy=(x_max, n_frames + 0.5), xytext=(0, n_frames + 0.5),
                arrowprops=dict(arrowstyle="->", color="black"), annotation_clip=False)
    ax.text(x_max, n_frames + 0.72, "time (schematic)", ha="right", va="top", fontsize=9)
    ax.set_title("Frames in flight: what may overlap and what may not",
                 fontsize=13, fontweight="bold", loc="left")
    save(fig, "frames_in_flight.png")


def draw_legend():
    entries = [
        (ONCE, None, "Once, with nothing else running"),
        (CPU, None, "CPU, one thread: one frame at a time. It does not wait for the\n"
                    "GPU between the stages of a frame"),
        ("white", "///", "CPU waits, here only: for a free set of frame resources.\n"
                         "This bounds the number of frames in flight"),
        (GPU, None, "GPU, writes only the frame's own resources: may overlap with other\n"
                    "frames. Inside a frame a stage waits for the one before, on the GPU"),
        (ORDERED, None, "GPU, in the order of the frames: one image is shown at a time"),
        (STOP, None, "Stop: no frame may be in flight. What all frames share (scene,\n"
                     "materials, lighting) is only read by them; changing it is a stop"),
    ]
    fig, ax = plt.subplots(figsize=(15.5, 1.9))
    rows = 3
    for i, (colour, hatch, text) in enumerate(entries):
        x, y = (i // rows) * 7.5, i % rows
        ax.add_patch(Rectangle((x, y - 0.3), 0.5, 0.6, facecolor=colour,
                               edgecolor=STOP if hatch else "black", hatch=hatch,
                               linewidth=0.8))
        ax.text(x + 0.65, y, text, ha="left", va="center", fontsize=9.5, linespacing=1.1)
    ax.set_xlim(-0.1, 15.0)
    ax.set_ylim(rows - 0.5, -0.5)
    ax.axis("off")
    save(fig, "frames_in_flight_legend.png")


def main():
    draw_frames()
    draw_legend()


if __name__ == "__main__":
    main()
