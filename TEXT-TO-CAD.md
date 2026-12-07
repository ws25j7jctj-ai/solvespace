# Text to CAD

Type what you want, in plain English, and SolveSpace draws it.

> "A 4 x 3 inch aluminum plate, 1/4 inch thick, with a 1/4 inch through hole
> 1/2 inch in from each corner."

SolveSpace sends the description to Claude (an AI model made by Anthropic).
Claude answers with a recipe for the part: sketches on the XY, YZ or ZX
plane (rectangles, circles, slots, outlines), each one extruded, cut,
or spun around an axis like a lathe part. SolveSpace then builds those
sketches and groups for you, the same way you'd draw them by hand. So you
can change any dimension, add constraints, or keep modeling afterward.

## Using it

1. Open **File > Text to CAD...** (or click **text to CAD** on the home
   screen of the property browser).
2. The first time, click **[set key]** and paste a Claude API key. To get
   one, sign in at https://platform.claude.com, add a little credit under
   Billing, and create a key under API Keys. It starts with `sk-ant-`.
   Each part costs a few cents.
3. Click **[type description]**, type the part, and press Enter.
   Say the sizes and where the holes go. Inches are assumed if you don't
   say.
4. Click **[make the part]**. It takes about half a minute. The part
   replaces the model that's open, and SolveSpace asks you to save that
   model first if it has changes.
5. Read the note under the button. Claude lists anything it had to assume,
   like a drill size for a tapped hole. Check the dimensions before you
   cut metal.
6. Save it with **File > Save**, or export it (for example
   **File > Export Triangle Mesh** for an STL, or **Export Surfaces** for a
   STEP file).

What it does well: plates, blocks, brackets, flanges, spacers, washers,
shafts, pins, bushings, slots, pockets and counterbores. What it doesn't do
yet: threads (they're shown as plain holes), fillets on 3d edges, chamfers
other than ones drawn into a sketch outline, and changing a model that's
already open. Every request starts a new model.

## Building it

### Windows

1. Install **Visual Studio 2022 Community** (free) with the "Desktop
   development with C++" option (that includes CMake), and
   **Git for Windows**.
2. Open "x64 Native Tools Command Prompt for VS 2022" from the Start menu
   and run:

   ```
   git clone --recurse-submodules <this repository's URL> solvespace
   cd solvespace
   mkdir build
   cd build
   cmake .. -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
   nmake
   ```

3. The program is `build\bin\solvespace.exe`. You can copy it anywhere,
   like the shop computer's desktop; it's a single file.

Text to CAD uses the `curl` program that comes with Windows 10 and 11.

If this code is in a GitHub repository, there's an easier way: every push
to the `master` branch runs the "CD" workflow under the **Actions** tab, and
the finished `.exe` can be downloaded from that run's **Artifacts**.

### macOS

```
xcode-select --install
brew install cmake
git clone --recurse-submodules <this repository's URL> solvespace
cd solvespace && mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DENABLE_OPENMP=OFF
make -j8
open bin/SolveSpace.app
```

### Linux

Follow the Linux steps in `README.md`, then run `build/bin/solvespace`.

## From the command line

```
solvespace-cli text-to-cad --describe "a 2 inch washer, 1/8 thick, 3/4 hole" --output washer.slvs
```

This uses the `ANTHROPIC_API_KEY` environment variable (or the key saved
from the GUI). Add `--save-recipe washer.json` to keep Claude's recipe, and
use `--recipe washer.json` instead of `--describe` to rebuild a part from a
saved recipe without calling Claude again.

## Notes

- The key is saved in SolveSpace's settings on this computer, as plain
  text. Anyone who can use this computer's account can read it.
- The description is sent to Anthropic's API. Don't put anything in it you
  wouldn't want to leave the shop.
- The code is in `src/texttocad.cpp`.
