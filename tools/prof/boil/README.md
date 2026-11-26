# Boiling (temporal flicker) tests

Hidden runs (run_game.ps1: the build DLL goes into the game folder for the run; the game and Sandbox X must stay closed).

- `boilrun.ps1` walks one path per variant with live switches, a frame stream per variant:
  `-Tag t -Spot 'x y z pitch yaw' -Time 15 -Variants 'a=cmd,cmd|b=cmd' -Frames 100 -Step 0.05 [-Bob 0.3] [-Turn 0.1] [-W 2560 -H 1440]`
  `[-Pre 'e_wind 1;e_vegetation_bending 1;e_vegetation_wind 1;crymt_gictl tonemap 3']` (the script turns wind off and
  tone mapping to the engine's by default; the user plays with wind and AgX punchy = tonemap 3).
  `-Ao` streams GTAO's occlusion, `-GiTex` the full-size GI share (a still second, then the walk), else the picture.
  Results: logs\userbugs\<tag>\ (stream.raw is large: 2560x1440 = 11 MB a frame; delete after use).
  Test at the user's resolution (2560x1440): at 1920x1080 leaves flicker differently and the pictures look soft.
- `mcres.py <dir> "(x0,y0,x1,y1)" a,b,c out.png`: the picture's flicker with the motion taken out (phase correlation per
  frame pair, the previous frame moved): residual / luma. The measure to use with view sway or turns.
- `boilrel.py <dir> "{'name':(x0,y0,x1,y1) fractions}"`: second temporal difference / mean (no motion compensation:
  only for straight walks; with turns it measures the panning).
- `aoboil.py <dir> "{regions}"`: -Ao / -GiTex streams: still / walk / mean per region (x 255).
- `imgheat.py`, `gipix2.py` (a pixel's values over frames), `giperiod.py` (repeats by frame mod 2/4/8), `ratioboil.py`,
  `frameat.py` (a frame of each variant as PNG).

Findings 2026-11-26 (village 1115 742 113, Angl -1 0 -25, 15:00): NOTES.md "CROWN BOIL 2026-11-26".
