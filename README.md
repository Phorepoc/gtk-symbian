# gtk-symbian

GTK 2.24.33 for [Phorepoc OS](https://github.com/Phorepoc), with the libraries it draws with and a GDK backend for the window server of the system. It is a package for the 32-bit and the 64-bit PC and is not part of any Phorepoc OS image.

| Library | Version | File |
|---|---|---|
| GTK, with the changes of Maemo Leste for touch screens | 2.24.33 | `phegtk.dll` |
| GDK, with the backend for the window server | 2.24.33 | `phegdk.dll` |
| ATK | 2.38.0 | `pheatk.dll` |
| Pango | 1.40.14 | `phepango.dll` |
| Cairo | 1.16.0 | `phecairo.dll` |
| gdk-pixbuf, with the PNG loader | 2.36.12 | `phepixbuf.dll` |
| HarfBuzz | 15.1.0 | `phehb.dll` |
| Fontconfig, with expat 2.5.0 | 2.14.2 | `phefontconfig.dll` |
| FreeType | 2.13.3 | `phefreetype.dll` |
| Pixman | 0.42.2 | `phepixman.dll` |
| libpng 1.6.43, with zlib 1.3.1 | | `phepng.dll` |
| the "pixmap" theme engine of GTK | 2.24.33 | `pixmap.dll` |

The upstream sources are downloaded at the versions in `recipes/pins.sh`, checked against their SHA-256, and are not copied into this repository.

The GDK backend has windows with an alpha channel and input shapes, takes taps and keys, and publishes the windows of a program to a window manager when one runs.

## Building

The build runs in a container of the [toolchain](https://github.com/Phorepoc/toolchain), `ghcr.io/phorepoc/web`. The host needs Docker and `phe` from the [pdk](https://github.com/Phorepoc/pdk). Architectures are `x32` (the 32-bit PC) and `x64` (the 64-bit PC); a build tree is for one of them.

1. Clone the repositories next to each other:

   ```sh
   for r in pdk core cxxrt glib-symbian gtk-symbian; do
     git clone https://github.com/Phorepoc/$r
   done
   ```

2. Say what is built, and in which container:

   ```sh
   export PHOREPOC_IMAGE=ghcr.io/phorepoc/web PHOREPOC_ARCH=x32
   PHOREPOC_ADAPTATIONS=
   for r in cxxrt glib-symbian gtk-symbian; do
     PHOREPOC_ADAPTATIONS=$PHOREPOC_ADAPTATIONS${PHOREPOC_ADAPTATIONS:+:}$PWD/$r
   done
   export PHOREPOC_ADAPTATIONS
   . gtk-symbian/package.conf
   ```

3. Get the source of the platform, and generate its headers:

   ```sh
   phe source fetch
   phe source export -a
   phe source mbg -a
   ```

4. Build the archives, then the components, then the package:

   ```sh
   phe image recipe prebuild
   phe component resources $COMPONENTS_x32
   phe component build -arch x32 $COMPONENTS_x32
   phe image recipe sis
   ```

The package is `build/sis/gtk-symbian-x32.sis`. For the 64-bit PC, use `x64` in steps 2 and 4.

The exports of the DLLs are frozen: `recipes/gen_defs.py` adds new names at the end of a `.def` file and never changes a number that is there.

## Testing

The test programs are components as well:

| Program | What it does |
|---|---|
| `pheglibtest` | runs GLib's own test programs and tests of the drawing libraries, with the results in the system log |
| `phecairowin` | draws with Cairo in a window |
| `phegdkwin` | a window that uses only GDK |
| `phegtkwin` | a window with GTK widgets |

## Installing and updating

Install the package of [glib-symbian](https://github.com/Phorepoc/glib-symbian) first. Then open the `.sis` file in File Manager, or install the package from the Catalogue. A newer version is installed over the old one.

## Folders

| Folder | What |
|---|---|
| `os/src/` | the DLLs, their `.def` files and the test programs |
| `os/src/gdksymbian/` | the GDK backend |
| `patches/leste/` | the changes of Maemo Leste to GTK |
| `patches/symbian/` | the changes to GTK for this system |
| `recipes/` | versions, download, build, package |
| `registry/` | the components for the build tools |

## Licence

Phorepoc's files are BSD-2-Clause ([LICENSE](LICENSE)). GTK, ATK, Pango and gdk-pixbuf are LGPL-2.1-or-later; the other libraries have licences of their own. [NOTICE](NOTICE) names every part, [LICENSES](LICENSES) has the texts, and [SOURCE-OFFER.txt](SOURCE-OFFER.txt) says where the source of a package is. Every library is a DLL of its own that can be replaced.
