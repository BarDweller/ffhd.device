# to generate assembler listing with LTO, add to LDFLAGS: -Wa,-adhln=$@.listing,--listing-rhs-width=200
# for better annotations add -dA -dP
# to generate assembler source with LTO, add to LDFLAGS: -save-temps=cwd

# Ensure wb13.adf is present if we are building the project
ifeq ($(MAKECMDGOALS),)
GOALS := all
else
GOALS := $(MAKECMDGOALS)
endif

ifneq ($(filter-out clean,$(GOALS)),)
ifeq ($(wildcard wb13.adf),)
$(error wb13.adf is missing! Please provide the Workbench 1.3 ADF image 'wb13.adf' in the root directory to build the project)
endif
endif

ifdef OS
	WINDOWS = 1
	SHELL = cmd.exe
endif

ifdef WINDOWS
	BARTMAN_BIN = C:/Users/Ozzy/.antigravity-ide/extensions/bartmanabyss.amiga-debug-1.8.2/bin/win32
	export PATH := $(BARTMAN_BIN);$(BARTMAN_BIN)/opt/bin;$(PATH)
	PREPROCESS = if exist preprocess_images.py python preprocess_images.py --region $(REGION)
else
	PREPROCESS = if [ -f preprocess_images.py ]; then python preprocess_images.py --region $(REGION); fi
endif

subdirs := support
VPATH = $(subdirs)
SOURCES = test_mount.c support/gcc8_c_support.c
s_sources := support/gcc8_a_support.s
cpp_objects := $(addprefix obj/,$(patsubst %.cpp,%.o,$(notdir $(cpp_sources))))
c_objects := $(addprefix obj/,$(patsubst %.c,%.o,$(notdir $(SOURCES))))
s_objects := $(addprefix obj/,$(patsubst %.s,%.o,$(notdir $(s_sources))))
vasm_sources := $(wildcard *.asm) $(wildcard $(addsuffix *.asm, $(subdirs)))
vasm_objects := $(addprefix obj/, $(patsubst %.asm,%.o,$(notdir $(vasm_sources))))
objects := $(cpp_objects) $(c_objects) $(s_objects) $(vasm_objects)
TEST_MOUNT_OBJS = $(objects) obj/da_test.o obj/fat32_test.o

program = out/test_mount
OUT = $(program)
CC = m68k-amiga-elf-gcc
AS = m68k-amiga-elf-as
VASM = vasmm68k_mot
XDFTOOL = C:/Users/Ozzy/AppData/Roaming/Python/Python314/Scripts/xdftool.exe

ifdef WINDOWS
	SDKDIR = $(abspath $(dir $(shell where $(CC)))..\m68k-amiga-elf\sys-include)
else
	SDKDIR = $(abspath $(dir $(shell which $(CC)))../m68k-amiga-elf/sys-include)
endif

REGION ?= PAL

# Auto-increment build number and get build date
BUILD_NUMBER := $(shell python -c "n=int(open('build_number.txt').read().strip());print(n)")
BUILD_DATE := $(shell python -c "import datetime;print(datetime.datetime.now().strftime('%Y-%m-%d %H:%M'))")

CCFLAGS   = -g -MP -MMD -m68000 -O2 -nostdlib -Icompat -Wextra -Wno-unused-function -Wno-volatile-register-var -fomit-frame-pointer -fno-tree-loop-distribution -flto -fwhole-program -fno-exceptions -ffunction-sections -fdata-sections -DBUILD_NUMBER=$(BUILD_NUMBER) -DBUILD_DATE='"$(BUILD_DATE)"' -DREGION_$(REGION)
FFHD_DEV_CCFLAGS = -g -MP -MMD -m68000 -O2 -nostdlib -Icompat -Wextra -Wno-unused-function -Wno-volatile-register-var -fomit-frame-pointer -fno-tree-loop-distribution -fno-exceptions -ffunction-sections -fdata-sections -DBUILD_NUMBER=$(BUILD_NUMBER) -DBUILD_DATE='"$(BUILD_DATE)"' -DREGION_$(REGION)
CPPFLAGS  = $(CCFLAGS) -fno-rtti -fcoroutines -fno-use-cxa-atexit
ASFLAGS   = -mcpu=68000 -g --register-prefix-optional -I$(SDKDIR)
LDFLAGS   = -Wl,--emit-relocs,--gc-sections,-Ttext=0,-Map=$(OUT).map
FFHD_DEV_LDFLAGS = -Wl,--emit-relocs,--gc-sections,-Ttext=0 -Wl,-u,romtag
VASMFLAGS = -m68000 -Felf -opt-fconst -nowarn=62 -dwarf=3 -quiet -x -I. -I$(SDKDIR)

FFHD_DEV_OBJS = obj/main.o obj/da.o obj/fat32.o obj/gcc8_c_support_dev.o obj/gcc8_a_support_dev.o
TEST_DRIVER_OBJS = obj/test_driver.o obj/gcc8_c_support.o obj/gcc8_a_support.o
TEST_DRIVER_LDFLAGS = -Wl,--emit-relocs,--gc-sections,-Ttext=0,-Map=out/test_driver.map

SETUP_HDD_OBJS = obj/setup_hdd.o obj/gcc8_c_support.o obj/gcc8_a_support.o
SETUP_HDD_LDFLAGS = -Wl,--emit-relocs,--gc-sections,-Ttext=0,-Map=out/setup_hdd.map


all: $(OUT).adf
	@echo Updating build info
	@python -c "n=int(open('build_number.txt').read().strip())+1;open('build_number.txt','w').write(str(n)+'\n')"
	@echo Generating amigahd.img
	@python make_amigahd.img.py	
	@python validate_geometry.py
	@$(PREPROCESS)

out/devs/ffhd.device: out/ffhd.device.elf
	@echo Elf2Hunk ffhd.device
	@python -c "import os; os.makedirs('out/devs', exist_ok=True)"
	@elf2hunk out/ffhd.device.elf out/devs/ffhd.device

out/ffhd.device.elf: $(FFHD_DEV_OBJS)
	@echo ====================================================
	@echo Building ffhd.device
	@echo ====================================================
	@echo Linking ffhd.device.elf
	@python -c "import os; os.makedirs('out', exist_ok=True)"
	@$(CC) $(FFHD_DEV_CCFLAGS) $(FFHD_DEV_LDFLAGS) -Wl,-Map=out/ffhd.device.map $(FFHD_DEV_OBJS) -o $@
	@m68k-amiga-elf-objdump --disassemble --no-show-raw-ins --visualize-jumps -S $@ > out/ffhd.device.s


$(OUT).exe: $(OUT).elf
	@echo Elf2Hunk $(program).exe
	@elf2hunk $(OUT).elf $(OUT).exe

out/test_driver.exe: out/test_driver.elf
	@echo Elf2Hunk test_driver.exe
	@elf2hunk out/test_driver.elf out/test_driver.exe

out/test_driver.elf: $(TEST_DRIVER_OBJS)
	@echo Linking test_driver.elf
	@python -c "import os; os.makedirs('out', exist_ok=True)"
	@$(CC) $(CCFLAGS) $(TEST_DRIVER_LDFLAGS) $(TEST_DRIVER_OBJS) -o $@
	@m68k-amiga-elf-objdump --disassemble --no-show-raw-ins --visualize-jumps -S $@ > out/test_driver.s

out/setup_hdd.exe: out/setup_hdd.elf
	@echo Elf2Hunk setup_hdd.exe
	@elf2hunk out/setup_hdd.elf out/setup_hdd.exe

out/setup_hdd.elf: $(SETUP_HDD_OBJS)
	@echo ====================================================
	@echo Building setup_hdd.exe
	@echo ====================================================
	@echo Linking setup_hdd.elf
	@python -c "import os; os.makedirs('out', exist_ok=True)"
	@$(CC) $(CCFLAGS) $(SETUP_HDD_LDFLAGS) $(SETUP_HDD_OBJS) -o $@
	@m68k-amiga-elf-objdump --disassemble --no-show-raw-ins --visualize-jumps -S $@ > out/setup_hdd.s


$(OUT).adf: $(OUT).exe out/test_driver.exe out/setup_hdd.exe out/devs/ffhd.device wb13/.unpacked
	@echo Staging pristine Amiga layout workspace with protection metadata...
	@python -c "import os, shutil, glob; \
		[os.makedirs(f'out/wb13/{d}', exist_ok=True) for d in ['c','devs','l','s']]; \
		[(shutil.copy(p, 'out/wb13/c/'+os.path.basename(p)), shutil.copy(p+'.uaem', 'out/wb13/c/'+os.path.basename(p)+'.uaem') if os.path.exists(p+'.uaem') else None) for p in glob.glob('wb13/c/*')]; \
		[(shutil.copy(p, 'out/wb13/l/'+os.path.basename(p)), shutil.copy(p+'.uaem', 'out/wb13/l/'+os.path.basename(p)+'.uaem') if os.path.exists(p+'.uaem') else None) for p in glob.glob('wb13/l/*')]; \
		shutil.copy('wb13/System/Format', 'out/wb13/c/Format'); \
		shutil.copy('wb13/System/Format.uaem', 'out/wb13/c/Format.uaem') if os.path.exists('wb13/System/Format.uaem') else None; \
		shutil.copy('wb13/setup_ffd0', 'out/wb13/s/startup-sequence'); \
		open('out/wb13/s/startup-sequence.uaem', 'w').write('-s--rwed 1989-08-15 14:52:00.00'); \
		shutil.copy('out/devs/ffhd.device', 'out/wb13/devs/ffhd.device'); \
		shutil.copy('out/test_driver.exe', 'out/wb13/test_driver.exe'); \
		shutil.copy('out/test_mount.exe', 'out/wb13/test_mount.exe'); \
		shutil.copy('out/setup_hdd.exe', 'out/wb13/c/setup_hdd'); \
		open('out/wb13/c/setup_hdd.uaem', 'w').write('-s--rwed 1989-08-15 14:52:00.00'); \
		shutil.copy('Mountlist', 'out/wb13/devs/Mountlist') if os.path.exists('Mountlist') else shutil.copy('wb13/devs/Mountlist', 'out/wb13/devs/Mountlist');"
	
	@echo Compiling bootable Amiga ADF via xdftool mapping...
	@python -c "import os; os.path.exists('out/test_mount.adf') and os.remove('out/test_mount.adf')"
	@$(XDFTOOL) $(OUT).adf create size=880K \
		+ format "TestMount" ofs \
		+ boot install \
		+ pack out/wb13

wb13/.unpacked: wb13.adf
	@python -c "import os, subprocess, shutil; os.path.exists('wb13') or (print('Unpacking wb13.adf...'), [os.remove('wb13' + ext) for ext in ['.xdfmeta', '.blkdev', '.bootcode'] if os.path.exists('wb13' + ext)], subprocess.run(['$(XDFTOOL)', 'wb13.adf', 'unpack', 'wb13', 'fsuae'], check=True), shutil.copy('support/wb13_custom/setup_ffd0', 'wb13/setup_ffd0'), shutil.copy('support/wb13_custom/setup_ram', 'wb13/setup_ram'), shutil.copy('support/wb13_custom/stage2', 'wb13/stage2'), shutil.copy('support/wb13_custom/Startup-Sequence', 'wb13/s/Startup-Sequence'), shutil.copy('support/wb13_custom/StartupII', 'wb13/s/StartupII'), shutil.copy('Mountlist', 'wb13/devs/Mountlist')); open('wb13/.unpacked', 'w').close()"

$(OUT).elf: $(TEST_MOUNT_OBJS)
	@echo ====================================================
	@echo Building test tools
	@echo ====================================================
	@echo Linking $(program).elf
	@python -c "import os; os.makedirs('out', exist_ok=True)"
	@$(CC) $(CCFLAGS) $(LDFLAGS) $(TEST_MOUNT_OBJS) -o $@
	@m68k-amiga-elf-objdump --disassemble --no-show-raw-ins --visualize-jumps -S $@ >$(OUT).s

clean:
	$(info Cleaning...)
ifdef WINDOWS
	@if exist obj del /q obj\*
	-@if exist out rmdir /s /q out
else
	@$(RM) -rf obj/* out/*
endif

-include $(TEST_MOUNT_OBJS:.o=.d) $(FFHD_DEV_OBJS:.o=.d) obj/test_driver.d obj/setup_hdd.d

# Device driver specific object compilation
obj/main.o: main.c
	$(info Compiling $< (device))
	@$(CC) $(FFHD_DEV_CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/da.o: da.c
	$(info Compiling $< (device))
	@$(CC) $(FFHD_DEV_CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/fat32.o: fat32.c
	$(info Compiling $< (device))
	@$(CC) $(FFHD_DEV_CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/gcc8_c_support_dev.o: support/gcc8_c_device.c
	$(info Compiling $< (device))
	@$(CC) $(FFHD_DEV_CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/gcc8_a_support_dev.o: support/gcc8_a_device.s
	$(info Assembling $< (device))
	@$(AS) $(ASFLAGS) --MD obj/gcc8_a_support_dev.d -o $@ $(CURDIR)/$<

$(cpp_objects) : obj/%.o : %.cpp
	$(info Compiling $<)
	@$(CC) $(CPPFLAGS) -c -o $@ $(CURDIR)/$<

$(c_objects) : obj/%.o : %.c
	$(info Compiling $<)
	@$(CC) $(CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/test_driver.o: test_driver.c
	$(info Compiling $<)
	@$(CC) $(CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/setup_hdd.o: setup_hdd.c
	$(info Compiling $<)
	@$(CC) $(CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/da_test.o: da.c
	$(info Compiling $< (test))
	@$(CC) $(CCFLAGS) -c -o $@ $(CURDIR)/$<

obj/fat32_test.o: fat32.c
	$(info Compiling $< (test))
	@$(CC) $(CCFLAGS) -c -o $@ $(CURDIR)/$<


$(s_objects): obj/%.o : %.s
	$(info Assembling $<)
	@$(AS) $(ASFLAGS) --MD $(@D)/$*.d -o $@ $(CURDIR)/$<

$(vasm_objects): obj/%.o : %.asm
	$(info Assembling $<)
	@$(VASM) $(VASMFLAGS) -dependall=make -depfile $(@D)/$*.d -o $@ $(CURDIR)/$<