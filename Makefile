# Roadkill recomp build (MSYS2 UCRT64 g++). See BUILDING.md. First time:  make gen vu1  then  make -j16
#   make          build/roadkill.exe (no console window)
#   make test     build/test/roadkill.exe (console, for scripted test runs)
#   make gen      C++ from the game program (ELF), into gen/
#   make vu1      C++ from the game's VU1 microcode (taken from the ELF), into gen_vu1/
CXX      := g++
CXXFLAGS := -std=c++17 -O1 -fwrapv -fno-strict-aliasing -Iruntime -Igen -w
RTFLAGS  := -std=c++17 -O2 -g -march=x86-64-v2 -fwrapv -fno-strict-aliasing -Iruntime -Igen -Wall -Wno-unused-function -Iffmpeg/include
# The game program from your own Roadkill (USA) disc: SLUS_206.87, copied out of the disc image (7-Zip opens .iso files).
ELF      ?= SLUS_206.87
# Optional: the Roadkill (Europe) disc's program, SLES_518.42. With it the build holds a patch that lets players use the
# Europe disc alone (runtime/eupatch.cpp); without it they need the USA disc.
EU_ELF   ?= SLES_518.42

GEN_SRC  := $(wildcard gen/f_*.cpp) gen/functable.cpp gen/eupatch.cpp
GEN_OBJ  := $(patsubst gen/%.cpp,build/gen/%.o,$(GEN_SRC))
VU_SRC   := $(wildcard gen_vu1/*.cpp)
VU_OBJ   := $(patsubst gen_vu1/%.cpp,build/vu/%.o,$(VU_SRC))
RT_SRC   := $(wildcard runtime/*.cpp)
RT_OBJ   := $(patsubst runtime/%.cpp,build/rt/%.o,$(RT_SRC))

all: build/roadkill.exe

build/recomp.exe: tools/recomp.cpp
	@mkdir -p build
	$(CXX) -std=c++17 -O2 -o $@ $<

# regenerate C++ from the ELF (run explicitly: make gen)
gen: build/recomp.exe overrides.txt eupatch
	@mkdir -p gen
	build/recomp.exe $(ELF) info overrides.txt gen 64

# the Europe disc patch (tools/mkpatch.cpp): made once, again with  make eupatch
build/mkpatch.exe: tools/mkpatch.cpp
	@mkdir -p build
	$(CXX) -std=c++17 -O2 -o $@ $< -static -lz
gen/eupatch.cpp:
	$(MAKE) eupatch
eupatch: build/mkpatch.exe
	@mkdir -p gen
	build/mkpatch.exe $(EU_ELF) $(ELF) gen/eupatch.cpp

build/gen/%.o: gen/%.cpp gen/funcs.h runtime/ps2rt.h runtime/mmi.h
	@mkdir -p build/gen
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/rt/%.o: runtime/%.cpp runtime/ps2rt.h runtime/rt.h runtime/gfx.h runtime/gs_hw.h
	@mkdir -p build/rt
	$(CXX) $(RTFLAGS) -c $< -o $@

# VU1 microcode -> C++ (run explicitly: make vu1). vu1/entries.txt: known entry points into the programs.
build/vu1gen.exe: tools/vu1gen.cpp runtime/vu1_core.h
	@mkdir -p build
	$(CXX) -std=c++17 -O1 -march=x86-64-v2 -w -o $@ $< -static
vu1: build/vu1gen.exe
	@mkdir -p gen_vu1
	build/vu1gen.exe gen_vu1 vu1/entries.txt $(ELF)
build/vu/%.o: gen_vu1/%.cpp runtime/vu1_core.h runtime/rt.h runtime/ps2rt.h runtime/gfx.h
	@mkdir -p build/vu
	$(CXX) $(RTFLAGS) -w -c $< -o $@
build/rt/vu1.o: runtime/vu1_core.h

build/rt/icon.o: res/roadkill.rc res/roadkill.ico
	@mkdir -p build/rt
	windres -i res/roadkill.rc -o $@ --include-dir res

# the played exe has no console window (-mwindows); the test exe keeps one, for its log output
build/roadkill.exe: $(GEN_OBJ) $(RT_OBJ) $(VU_OBJ) build/rt/icon.o
	$(CXX) -o $@ $^ -static -mwindows -lgdi32 -luser32 -lwinmm -lhid -lsetupapi -ld3d11 -ldxgi -ld3dcompiler_47 -ldxguid -lole32 -lwindowscodecs -luuid -lws2_32 -lcomdlg32 -lz ffmpeg/lib/libavcodec.dll.a ffmpeg/lib/libavutil.dll.a
	cp ffmpeg/bin/avcodec-*.dll ffmpeg/bin/avutil-*.dll build/

# Separate exe for scripted tests, so a rebuild never has to replace the one being played: make test
test: build/test/roadkill.exe
build/test/roadkill.exe: $(GEN_OBJ) $(RT_OBJ) $(VU_OBJ) build/rt/icon.o
	@mkdir -p build/test
	$(CXX) -o $@ $^ -static -lgdi32 -luser32 -lwinmm -lhid -lsetupapi -ld3d11 -ldxgi -ld3dcompiler_47 -ldxguid -lole32 -lwindowscodecs -luuid -lws2_32 -lcomdlg32 -lz ffmpeg/lib/libavcodec.dll.a ffmpeg/lib/libavutil.dll.a
	cp ffmpeg/bin/avcodec-*.dll ffmpeg/bin/avutil-*.dll build/test/

.PHONY: all gen vu1 test eupatch
