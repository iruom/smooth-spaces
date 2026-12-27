PREFIX   ?= $(HOME)/.local
SPEED    ?= 1
BIN       = smooth-spaces
LABEL     = smooth-spaces
TARGET    = $(PREFIX)/bin/$(BIN)
PLIST     = $(HOME)/Library/LaunchAgents/$(LABEL).plist
LAUNCHCTL ?= launchctl
DOMAIN    = gui/$$(id -u)
CFLAGS   ?= -O2 -Wall -Wextra

$(BIN): smooth-spaces.c
	$(CC) -std=gnu11 $(CFLAGS) -o $@ $< -framework ApplicationServices -framework CoreFoundation
	codesign -f -s - -i $(LABEL) $@

test: $(BIN)
	./$(BIN) --test

# 中身が同じなら実行ファイルを置き換えない。置き換えると、許可がやり直しになる。
install: $(BIN)
	@if pgrep -x iss >/dev/null; then echo "iss is running and handles the same swipes. Uninstall it first."; exit 1; fi
	mkdir -p "$(PREFIX)/bin" "$(HOME)/Library/LaunchAgents"
	-$(LAUNCHCTL) bootout $(DOMAIN)/$(LABEL) 2>/dev/null
	cmp -s $(BIN) "$(TARGET)" || install -S -m 755 $(BIN) "$(TARGET)"
	sed -e 's|@TARGET@|$(TARGET)|' -e 's|@SPEED@|$(SPEED)|' -e 's|@LABEL@|$(LABEL)|' launchagent.plist.in > "$(PLIST)"
	plutil -lint "$(PLIST)"
	sleep 1
	$(LAUNCHCTL) bootstrap $(DOMAIN) "$(PLIST)"
	@echo "Installed. Turn on smooth-spaces in System Settings > Privacy & Security > Accessibility."
	@echo "If it is not listed, drag this file into the list: $(TARGET)"

# 止めるだけで、ファイルは消さない。消すものは案内する。
uninstall:
	-$(LAUNCHCTL) bootout $(DOMAIN)/$(LABEL) 2>/dev/null
	@echo "Stopped. To remove it completely, move these files to the Trash:"
	@echo "  $(TARGET)"
	@echo "  $(PLIST)"
	@echo "and delete smooth-spaces from the Accessibility list."

.PHONY: test install uninstall
