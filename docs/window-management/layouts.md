---
title: Layouts
description: Configure and switch between different window layouts.
---

## Supported Layouts

mangowm supports a variety of layouts that can be assigned per tag.

- `tile`
- `scroller`
- `monocle`
- `grid`
- `deck`
- `center_tile`
- `vertical_tile`
- `right_tile`
- `vertical_scroller`
- `vertical_grid`
- `vertical_deck`
- `dwindle`
- `fair`
- `vertical_fair`

---

## Scroller Layout

The Scroller layout positions windows in a scrollable strip, similar to PaperWM.

### Configuration

| Setting | Default | Description |
| :--- | :--- | :--- |
| `scroller_structs` | `20` | Width reserved on sides when window ratio is 1. |
| `scroller_default_proportion` | `0.9` | Default width proportion for new windows. |
| `scroller_focus_center` | `0` | Always center the focused window (1 = enable). |
| `scroller_prefer_center` | `0` | Center focused window only if it was outside the view. |
| `scroller_prefer_overspread` | `1` | Allow windows to overspread when there's extra space. |
| `edge_scroller_pointer_focus` | `1` | Focus windows even if partially off-screen. |
| `edge_scroller_focus_allow_speed` | `0.0` | Allow pointer focus to happen if the pointer moves at a speed greater than this value. |
| `scroller_proportion_preset` | `0.5,0.8,1.0` | Presets for cycling window widths. |
| `scroller_ignore_proportion_single` | `1` | Ignore proportion adjustments for single windows. |
| `scroller_default_proportion_single` | `1.0` | Default proportion for single windows in scroller. **Requires `scroller_ignore_proportion_single=0` to take effect.** |

> **Warning:** `scroller_prefer_overspread`, `scroller_focus_center`, and `scroller_prefer_center` interact with each other. Their priority order is:
>
> **scroller_prefer_overspread > scroller_focus_center > scroller_prefer_center**
>
> To ensure a lower-priority setting takes effect, you must set all higher-priority options to `0`.

```ini
# Example scroller configuration
scroller_structs=20
scroller_default_proportion=0.9
scroller_focus_center=0
scroller_prefer_center=0
scroller_prefer_overspread=1
edge_scroller_pointer_focus=1
edge_scroller_focus_allow_speed=0.0
scroller_default_proportion_single=1.0
scroller_proportion_preset=0.5,0.8,1.0
```

---

## Master-Stack Layouts

These settings apply to layouts like `tile` and `center_tile`.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `new_is_master` | `1` | New windows become the master window. |
| `default_master_factor` | `0.55` | The split ratio between master and stack areas. |
| `default_master_count` | `1` | Number of allowed master windows. |
| `center_master_overspread` | `0` | (Center Tile) Master spreads across screen if no stack exists. |
| `center_when_single_stack` | `1` | (Center Tile) Center master when only one stack window exists. |

```ini
# Example master-stack configuration
new_is_master=1
smart_gaps=0
default_master_factor=0.55
default_master_count=1
tag_num=9
tag_gather=0
```

---

## Dwindle Layout

The Dwindle layout arranges windows as a binary tree of recursive splits. Each new window splits the focused window's container, producing a spiral-like tiling.

### Configuration

| Setting | Default | Description |
| :--- | :--- | :--- |
| `dwindle_split_ratio` | `0.5` | Ratio used for new splits (`0.05`–`0.95`). |
| `dwindle_smart_split` | `0` | Pick the split axis from the cursor's position inside the focused window. The new window appears on the cursor's side. |
| `dwindle_horizontal_split` | `1` | Side-by-side splits: where the new window goes. `0` = follow cursor, `1` = right, `2` = left. |
| `dwindle_vertical_split` | `1` | Top/bottom splits: where the new window goes. `0` = follow cursor, `1` = below, `2` = above. |
| `dwindle_preserve_split` | `0` | Keep the sibling's split orientation when a window is closed. |
| `dwindle_drop_simple_split` | `1` | Drag-to-tile drop preview. `1` = 2-zone preview matching `dwindle_split_ratio`, `0` = 4-quadrant preview. |
| `dwindle_manual_split` | `0` | Manually split windows mode. |

```ini
# Example dwindle configuration
dwindle_split_ratio=0.5
dwindle_smart_split=0
dwindle_horizontal_split=0
dwindle_vertical_split=0
dwindle_preserve_split=0
dwindle_drop_simple_split=1
```

---

## Fair Layout

The Fair layout places windows in the most compact grid that fits them: the
number of columns is `ceil(sqrt(n))` and the number of rows follows from it
(`vertical_fair` is the same grid with the axes swapped). Columns, or rows, can
be capped so the grid stops growing in one direction.

The limit names the **screen** axis, so `cols,3` means "at most 3 columns on
screen" in both `fair` and `vertical_fair`. Each layout has its own key and only
one axis can be limited per layout.

### Configuration

| Setting | Default | Description |
| :--- | :--- | :--- |
| `fair_limit` | `none` | Limit for the `fair` layout: `none`, `cols,<1-99>` or `rows,<1-99>`. |
| `vertical_fair_limit` | `none` | Limit for the `vertical_fair` layout: `none`, `cols,<1-99>` or `rows,<1-99>`. |

- `cols,<n>`: the grid never gets more than `n` columns; extra windows add rows.
- `rows,<n>`: the grid never gets more than `n` rows; extra windows add columns.
- `none`: no limit, the balanced `ceil(sqrt(n))` grid is used.

In TOML the value is a string (`fair_limit = "cols,3"`) or an array
(`fair_limit = ["cols", 3]`).

```ini
# Example fair configuration
fair_limit=cols,3
vertical_fair_limit=rows,2
```

---

## Monocle Layout

The Monocle layout shows a single window at a time, with the other windows on the tag stacked behind it.

### Configuration

| Setting | Default | Description |
| :--- | :--- | :--- |
| `monocle_tab_mode` | `1` | Auto merge stacked windows into a tab in monocle layout. |
| `monocle_right_button_close` | `0` | Right click on the tab bar closes that window. |
| `monocle_no_border` | `0` | Remove window borders from tiled windows (including maximized ones) while the monocle layout is active. |
| `monocle_no_gap` | `0` | Remove gaps around tiled windows (including maximized ones) while the monocle layout is active. |
| `monocle_no_radius` | `0` | Remove window corner radii (including maximized ones) while the monocle layout is active. |

```ini
# Example monocle configuration
monocle_tab_mode=1
monocle_right_button_close=0
monocle_no_border=0
monocle_no_gap=0
monocle_no_radius=0
```

---

## Deck Layout

The Deck layout keeps the master area visible and stacks the remaining windows as a deck of cards.

### Configuration

| Setting | Default | Description |
| :--- | :--- | :--- |
| `deck_tab_mode` | `1` | Auto merge stack area windows into a tab in deck layout. |

```ini
# Example deck configuration
deck_tab_mode=1
```

---

## Switching Layouts
| Setting | Default | Description |
| :--- | :--- | :--- |
| `circle_layout` | - | A comma-separated list of layouts `switch_layout` cycles through,the value sample:`tile,scroller`. |

You can switch layouts dynamically or set a default for specific tags using [Tag Rules](/wm/window-management/rules#tag-rules).

**Keybinding Examples:**

```ini
# Cycle through layouts
circle_layout=grid,scroller,tile
bind=SUPER,n,switch_layout

# Set specific layout
bind=SUPER,t,setlayout,tile
bind=SUPER,s,setlayout,scroller
```
