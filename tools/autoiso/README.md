# Auto ISO (`350d/autoiso.c`)

While the shutter button is half-pressed, the camera uses the lowest ISO,
from 100 up to your maximum, that is enough:

| Mode | Enough means |
|---|---|
| Av, P, A-DEP | a shutter speed of 1/(1.6 x focal length) or faster |
| Tv | the lens can open far enough for your shutter speed |
| M, basic zone | not used |

It's worked out about four times a second, so it follows recomposing, light,
zoom, settings and exposure compensation. After the release your own ISO is
put back. How it works is in the comment at the top of `autoiso.c`.

- **Set the maximum:** INFO menu, entry `2:Auto ISO`. Right raises it, left
  lowers it: Off, Max 400, 800, 1600, 3200. It's off at first. The choice is
  kept in `config/settings` on the card; the `config` folder is created if
  it's missing.
- **Display:** the camera's ISO display keeps showing your own ISO. The photo
  and its EXIF have the one used.
- **One Shot AF with evaluative metering:** the camera locks the brightness
  while you hold the half-press, so only the zoom and the settings change
  the ISO then. AI Servo follows the light.
- **P and A-DEP:** the camera picks the aperture by its own rules, so the ISO
  is corrected from the shutter speed it chose. That can end up to one stop
  higher than strictly needed, and can take two or three looks (about half a
  second).
- **AE lock (`*`):** the ISO stays as it is until a shot, or until 5 s after
  you let go of the buttons. Hold `*` for about 0.3 s: a shorter tap can fall
  between two looks. With C.Fn 4 changed from 0, `*` isn't AE lock and is
  ignored; AE lock on the shutter button isn't recognised as a lock.
- **Limits:** `ISO_MIN` and `CROP_X5` in `autoiso.c`.
- **To leave it out:** remove `POSITION_AUTOISO` from `user_settings.txt` and
  renumber the entries after it.

## Checks without a camera

    sh tools/autoiso/hosttest/run.sh      # the real task against a fake MPU
    python3 tools/check_binary.py         # after `make` in 350d/

## Camera test

Run twice on 2026-12-26, 34 photos in all. Everything works: Av (also with
+1 compensation and AE lock), Tv, P, A-DEP, up to ISO 3200, and M keeps your
own ISO. In the first run P kept too high an ISO for a bare lamp; that's fixed
and checked. All at 55 mm with one f/2.8 lens: not tested with a lens whose
widest aperture changes with the zoom.

A-DEP often stops down a lot (f/13 and f/22 in the test), so indoors it soon
reaches the maximum ISO.

There's no log in this build; the EXIF of the photos tells the
result. Evaluative metering, C.Fn 4 at 0, your own ISO at 400, picture review
on. Use a scene with steady light where ISO 100 is too slow.

1. **Menu.** Set Auto ISO to Max 1600. Switch the camera off and on, and look
   at the entry. Expected: Max 1600, and a `config` folder on the card.
2. **Compensation.** Av. Take a photo at compensation 0 and one at +1 of the
   same scene, same zoom and aperture. Expected: the +1 photo is one stop
   brighter, and its shutter is still 1/(1.6 x focal length) or faster,
   unless it's at ISO 1600.
3. **Recompose.** Av, AI Servo. Hold the half-press, move from a bright to a
   dark part and take the photo there. Expected: the shutter speed in the
   viewfinder recovers within about half a second. Notice whether focusing
   feels slower than with Auto ISO off.
4. **AE lock.** Av, AI Servo. Hold the half-press on a bright part, press `*`
   for half a second, move to the dark part, zoom in, and take the photo.
   Expected: the shutter speed doesn't change after `*`.
5. **Tv.** 1/250. Take one photo. Expected: well exposed, or f/2.8 and
   ISO 1600 if it's too dark for that.
6. **P**, then **A-DEP.** One photo each. Expected: 1/(1.6 x focal length) or
   faster, unless it's at ISO 1600.
7. **Max 3200.** Av, a dark scene. Expected: ISO 3200 in the EXIF.
8. **M.** One photo. Expected: ISO 400, your own.
