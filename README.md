# ffhd.device — Amiga FlashFloppy Direct Hard Drive Device

`ffhd.device` is a custom Amiga `.device` driver that allows unexpanded Amiga computers (such as the Amiga 500, 600, 1000, and 2000) to mount a high-capacity (*) OFS hard drive partition directly from a USB stick plugged into a Gotek floppy emulator via the FlashFloppy Direct Access protocol. 

It's very much a prototype, and is extremely slow, but wooooooh! You can now boot a hdf image from a Gotek HXC/FlashFloppy connected to the Amiga Floppy Port.

(*) 32MB .. wooooh ;)

![Screenshot of ffhd.device boot](screenshot.jpg)



---

## Features
* **Direct Access Mode:** Communicates with Gotek/FlashFloppy hardware directly to read/write hard disk sector arrays in raw blocks.
* **Bootable Bootstrap:** Integrates a custom bootstrap loader (`setup_hdd.exe`) that can load the driver, remap the assigns, hides df0/df1, and chainloads ffd0:s/startup-sequence. (This can be done by scripts, but scripts were slower, and required copying and assigning everything to ram, running it from there, reassigning everything to the hdd, completing the load from hdd, and then cleaning up ram. Setup_hdd does all that, and a little more.)
* **Multi Target Generation:**
  * **(`out/AMIGAHD.IMG`):** Raw Amiga OFS partition image to write to a physical USB stick for real hardware.
  * **(`out/mock_usb.img`):** FAT32 container wrapping the Amiga block volume for direct debugging under WinUAE (more below)
  * **(`out/devs/ffhd.device`):** The driver itself, suitable for copying to a real Amiga system
  * **(`out/test_driver.exe`):** A small test harness to test the driver.. just dumps root fs of amigahd.img from stick.
  * **(`out/test_mount.exe`):** A small test harness to test direct access mode.. 

---

## Build Requirements

1. **BartmanAbyss VSCode Amiga C/C++ Extension**
2. **Python 3:**
   * Required for running target formatting and validation scripts.
   * `amitools` (`xdftool`) must be installed and accessible.
3. **Workbench 1.3 ADF:**
   * Place a copy of `wb13.adf` in the root directory. The build system will automatically check for it and extract the system folders (`c`, `l`, `libs`, `devs`, `s`) to populate the pristine workspace. *I CAN'T HELP YOU WITH THIS!! Please don't ask =)*

---

## Quick Start

### 1. Clone the repository
```bash
git clone https://github.com/BarDweller/ffhd.device.git
cd ffhd.device
```

### 2. Put `wb13.adf` in the root
Place your Workbench 1.3 floppy disk image as `wb13.adf` in the project root.

### 3. Build the project
Run standard GNU Make:
```bash
make
```

The Makefile will automatically:
1. Verify `wb13.adf` exists (and halt with an early-exit warning if it is missing).
2. Unpack `wb13.adf` using `xdftool` if the `wb13/` source directory is missing.
3. Copy customized startup sequence scripts and Mountlist configurations into the target directory.
4. Compile the direct-access device driver `ffhd.device`, test tools, and the bootstrap loader `setup_hdd`.
5. Assemble the bootable ADF floppy and synthesize the target hard drive images.
6. Run `validate_geometry.py` to check sectors, cylinders, and root block alignments.

### 4. Clean the workspace
If you need to wipe build objects and clean targets:
```bash
make clean
```

---

## Repository Structure

* [make_amigahd.img.py](make_amigahd.img.py) - Image builder that packs OFS partition files and constructs the FAT32 wrapper. Use AMIGAHD.IMG as a winuae hdd image, use mock_usb.img with the modified winuae with direct-access mode.
* [validate_geometry.py](validate_geometry.py) - Verification script ensuring partition layout matches expected cylinders and sector structures.
* [da.c](da.c) & [da.h](da.h) - The main direct-access mode code.
* [main.c](main.c) - Device driver framework, and worker loop init, deferrs to da.c
* [fat32.c](fat32.c) & [fat32.h](fat32.h) - Lightweight FAT32 read/write implementation.
* [setup_hdd.c](setup_hdd.c) - CLI boot redirection program.
* [support/wb13_custom/](support/wb13_custom/) - Various shell scripts that were handy during development.

## Notes

This is very much a prototype, it seems pretty solid to me now, but I'll admit that a lot of AI's helped me get it across the finish line, and it's possible there could still be the odd issue in there =) It's also sloooow.. which is partly because the direct access protocol to the usb stick has more overhead than sector access to the floppy drive.. even allowing for not having to step the head, we're still writing commands to the drive as a sector, then reading back tracks as replies.. that it works at all is testament to the flexibility of the kickstart 1.3 drivers. 

Also, this might very well be kickstart .3 only for now, to make it work on ks 2.0 will likely need a few updates, and may actually make the code cleaner.. but I haven't tried it yet =) the driver does some .. entertaining stuff to patch df0 (and df1 for the emulator), because we can't allow the OS to try to use the drive once we put it into direct access mode. 

Let the build create the amigahd.img and load that as a hdd image in winuae if you want to populate it with other stuff.. 

I built this with an AI modded version of winaue that added code to emulate direct access mode for df0, but it came with issues, where enabling a direct-access fat32 image for df0 somehow side-effected df1 to being sort-of present, except sort of not, hence the defaults on the boot disk are set to disable df1, if you have a real df1, consider editing s:startup-sequence on the generated disk to remove the DF1 arguments to setup_hdd.exe .. if you leave them there, setup_hdd patches the df1 task handler to lie & say no disk is present. 

By default it patches the amigahd startup sequence to add echoes that slow it down, but also at least let you know it didn't crash =) 

Tested on real a500/ks1.3, stock except for gotek hdd emulator, with flashfloppy running on it.

If you want to change the hdd side, there's likely a few places that will need changing, because ks1.3 doesn't have the TD_GEOMETRY bit, the drive cylinders/heads etc has to be passed.. setup_hdd.exe takes args for this, but has defaults that match the image built by the python script. If you want to use this driver without setup_hdd.exe you'll need a Mountlist entry, with the right geometry, there's one included in the repo. Without setup_hdd.exe though, you're pretty much on your own trying to manage how df0 is handled after the hdd is mounted. 

If setup_hdd.exe is run from a script, it can be told to chain on to another script, by default, it will chain to s/startup-sequence of the mounted drive. There's an arg to override this, but I haven't tested it in a while ;). If you don't run it from a script, it'll drop you back to your shell after mounting the drive and patching all the system assigns to the drive (so if you already booted from a hdd, probably best NOT to use setup_hdd, as it will mess up all the assigns).

After loading, there's around 287864 free on an unexpanded amiga 500.. You could increase that a little if you reduce the buffers allocated to ffd0, or there might be scope to reduce it a bit more in the code.. but it's not too bad.. 

## Feedback

If you end up using this .. for pretty much anything really, I'd be interested to hear how it goes for you.. Raise an issue on the repo with any comments or how it went =) 

## Issues
- the test_mount.adf might not be building correctly.. it works in winuae, but my flashfloppy doesn't like booting it.. I just told winuae to create a bootable disk and copied everything from the test_mount disk to the winuae disk, then used that to boot.. messy, and I'll fix it once I figure out where the problem is. 
- It would be nice to get it running on ks 2.0, and maybe os 3.0 as well.. but that's a ways off yet.
- I'll see if I can't clean up the flash floppy emulation patch for winuae, but I really think it's broken something nasty inside winuae with df1 ;) 
- The amiga hdd file MUST be called AMIGAHDD.IMG on the USB stick for the driver to find it. And it MUST be stored contiguously (at 32mb that's unlikely to be an issue), trying to handle fat32 chains in <512k of ram just isn't practical

## Contributions

If you know what you are doing, please feel free to fork this and improve it.. I'll happily accept PR requests back in =)



