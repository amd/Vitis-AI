VPP          := v++
AIECOMPILER  := v++ -c --mode aie
PART         ?= xc2ve3858-ssva2112-2MP-e-S
TARGET       ?= hw

LIBADF       := training-libadf.a

.PHONY: all clean

all: $(LIBADF)

$(LIBADF): graph.cpp graph.h scan.h loop.cpp
	$(AIECOMPILER) -t $(TARGET) --part $(PART) --aie.output-archive $(LIBADF) $<

clean:
	rm -rf Work *.log *.a *.csv *.db .Xil
