# SPDX-License-Identifier: BSD-3-Clause
# MediaWiki uses PNGs. Reuse the same address figures as the README.

PLANTUML ?= plantuml
RSVG_CONVERT ?= rsvg-convert
PUML_SRCS := $(wildcard *.puml)
PNG_OUTS  := $(patsubst %.puml,rendered/%.png,$(PUML_SRCS))
PNG_OUTS  += rendered/Open-IOV-GPU-Address-Spaces.png rendered/Open-IOV-GMMU-Page-Walk.png

.PHONY: all clean

all: $(PNG_OUTS)

rendered:
	mkdir -p rendered

rendered/%.png: %.puml theme.iuml | rendered
	$(PLANTUML) -nometadata -tpng -o rendered $<

rendered/Open-IOV-GPU-Address-Spaces.png: ../../assets/gmmu-isolation.svg | rendered
	$(RSVG_CONVERT) -w 2400 -o $@ $<

rendered/Open-IOV-GMMU-Page-Walk.png: ../../assets/gmmu-page-walk.svg | rendered
	$(RSVG_CONVERT) -w 2400 -o $@ $<

clean:
	rm -rf rendered/*.png
