# Top-level Makefile — delegates to subdirectory.
#
# There is no kernel driver for renku-usbdac: Haiku's in-tree usb_audio
# driver already publishes the DAC as /dev/audio/hmulti/<name>. This
# project is a userspace tool that tells the Media server to make the
# USB DAC the default physical audio output.

LAUNCH_DIR ?= /boot/home/config/settings/launch

.PHONY: all userspace clean install install-userspace install-launch

all: userspace

userspace:
	$(MAKE) -C userspace

clean:
	-$(MAKE) -C userspace clean

install: install-userspace install-launch

install-userspace:
	$(MAKE) -C userspace install

# A launch_daemon job that keeps `renku-usbdac watch` running on login,
# so hot-plug and hot-unplug of the DAC are handled automatically.
install-launch:
	install -d $(DESTDIR)$(LAUNCH_DIR)
	install -m 0644 launch/renku-usbdac $(DESTDIR)$(LAUNCH_DIR)/renku-usbdac
