DOMAIN := skydive-niri
SOURCES := native/overlay/skydive-ui.c gnome/extension.js toolbar/skydive.py
PO := $(wildcard *.po)
MO := $(patsubst %.po,../locale/%/LC_MESSAGES/$(DOMAIN).mo,$(PO))

.DELETE_ON_ERROR:
.PHONY: all update check
all: $(MO)

../locale/%/LC_MESSAGES/$(DOMAIN).mo: %.po
	mkdir -p $(@D)
	msgfmt --check -o $@ $<

$(DOMAIN).pot: $(addprefix ../,$(SOURCES)) Makefile
	xgettext --directory=.. --from-code=UTF-8 --keyword=_ --add-comments=Translators: \
		--add-location=file --package-name=$(DOMAIN) --output=$@ $(SOURCES)

update: $(DOMAIN).pot
	set -e; for po in $(PO); do msgmerge --update --backup=none "$$po" $<; done

check: $(DOMAIN).pot all
	msgcmp --no-fuzzy-matching en.po $<
