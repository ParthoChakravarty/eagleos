.PHONY: all build run menuconfig clean

all: build

build:
	./build.sh

run:
	./run.sh

menuconfig:
	./scripts/menuconfig.sh

clean:
	./clean.sh
