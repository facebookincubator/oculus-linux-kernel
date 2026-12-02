all:
	$(MAKE) -C st21nfc $(KBUILD_OPTIONS)
	$(MAKE) -C st54spi $(KBUILD_OPTIONS)

modules_install:
	$(MAKE) -C st21nfc modules_install
	$(MAKE) -C st54spi modules_install

clean:
	$(MAKE) -C st21nfc clean
	$(MAKE) -C st54spi clean

%:
	$(MAKE) -C st21nfc $@ $(KBUILD_OPTIONS)
	$(MAKE) -C st54spi $@ $(KBUILD_OPTIONS)

