# Builds chlorine-creport and the Chlorine app, and lays out what goes on the SD card in build/sd.
# Both parts carry this version; built on their own, they are "dev".
export CHLORINE_VERSION := 1.2.0

all:
	$(MAKE) -C chlorine-creport
	$(MAKE) -C chlorine-nro
	mkdir -p build/sd/switch
	cp -R chlorine-creport/build/sd/kaihen build/sd/
	cp chlorine-nro/chlorine.nro build/sd/switch/

clean:
	$(MAKE) -C chlorine-creport clean
	$(MAKE) -C chlorine-nro clean
	rm -rf build

.PHONY: all clean
