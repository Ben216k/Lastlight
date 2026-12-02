# Builds lastlight-creport and the Lastlight app, and lays out what goes on the SD card in build/sd.
# Both parts carry this version; built on their own, they are "dev".
export LASTLIGHT_VERSION := 1.0.0

all:
	$(MAKE) -C lastlight-creport
	$(MAKE) -C lastlight-nro
	mkdir -p build/sd/switch
	cp -R lastlight-creport/build/sd/kaihen build/sd/
	cp lastlight-nro/lastlight.nro build/sd/switch/

clean:
	$(MAKE) -C lastlight-creport clean
	$(MAKE) -C lastlight-nro clean
	rm -rf build

.PHONY: all clean
