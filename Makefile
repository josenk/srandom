TARGET_MODULE:=srandom
obj-m += $(TARGET_MODULE).o

all:
	make -C /lib/modules/$(shell uname -r)/build M=$(shell pwd) modules
	@$(MAKE) sign-module

sign-module:
	@if grep -q "CONFIG_MODULE_SIG=y" /boot/config-$(shell uname -r) 2>/dev/null; then \
		echo "Kernel requires signed modules. Signing $(TARGET_MODULE).ko..."; \
		SIGN_FILE_SCRIPT=""; \
		PRIV_KEY=""; \
		CERT_KEY=""; \
		if [ -f /lib/modules/$(shell uname -r)/build/scripts/sign-file ]; then \
			SIGN_FILE_SCRIPT="/lib/modules/$(shell uname -r)/build/scripts/sign-file"; \
		elif [ -f /usr/src/linux-headers-$(shell uname -r)/scripts/sign-file ]; then \
			SIGN_FILE_SCRIPT="/usr/src/linux-headers-$(shell uname -r)/scripts/sign-file"; \
		fi; \
		if [ -f /lib/modules/$(shell uname -r)/build/certs/signing_key.pem ]; then \
			PRIV_KEY="/lib/modules/$(shell uname -r)/build/certs/signing_key.pem"; \
			CERT_KEY="/lib/modules/$(shell uname -r)/build/certs/signing_key.x509"; \
		elif [ -f /usr/src/linux-headers-$(shell uname -r)/certs/signing_key.pem ]; then \
			PRIV_KEY="/usr/src/linux-headers-$(shell uname -r)/certs/signing_key.pem"; \
			CERT_KEY="/usr/src/linux-headers-$(shell uname -r)/certs/signing_key.x509"; \
		elif [ -f /usr/src/kernel-keys/signing_key.priv ]; then \
			PRIV_KEY="/usr/src/kernel-keys/signing_key.priv"; \
			CERT_KEY="/usr/src/kernel-keys/signing_key.x509"; \
		fi; \
		if [ -n "$$SIGN_FILE_SCRIPT" ] && [ -n "$$PRIV_KEY" ] && [ -f "$$PRIV_KEY" ] && [ -f "$$CERT_KEY" ]; then \
			SUDO=""; \
			if [ ! -r "$$PRIV_KEY" ]; then \
				echo "Private key $$PRIV_KEY is not readable by $$(id -un); using sudo for signing."; \
				SUDO="sudo"; \
			fi; \
			$$SUDO $$SIGN_FILE_SCRIPT sha256 $$PRIV_KEY $$CERT_KEY ./$(TARGET_MODULE).ko || exit 1; \
			echo "Module signed successfully."; \
		else \
			echo "Warning: Kernel signing keys not found. Module will not be signed."; \
			echo "To fix this, run the following commands:"; \
			echo "  sudo mkdir -p /usr/src/kernel-keys"; \
			echo "  sudo openssl genrsa -out /usr/src/kernel-keys/signing_key.priv 2048"; \
			echo "  sudo openssl req -new -x509 -key /usr/src/kernel-keys/signing_key.priv \\"; \
			echo "    -out /usr/src/kernel-keys/signing_key.x509 -days 3650 \\"; \
			echo "    -subj \"/C=US/ST=Local/L=Local/O=Local/CN=Module Signing Key\""; \
			echo "  sudo chmod 600 /usr/src/kernel-keys/signing_key.priv"; \
			echo "  sudo chmod 644 /usr/src/kernel-keys/signing_key.x509"; \
			echo "Then rebuild with 'sudo make clean && sudo make'"; \
		fi; \
	fi

generate-keys:
	@echo "Generating module signing keys..."
	sudo mkdir -p /usr/src/kernel-keys
	sudo openssl genrsa -out /usr/src/kernel-keys/signing_key.priv 2048
	sudo openssl req -new -x509 -key /usr/src/kernel-keys/signing_key.priv \
		-out /usr/src/kernel-keys/signing_key.x509 -days 3650 \
		-subj "/C=US/ST=Local/L=Local/O=Local/CN=Module Signing Key"
	@echo "Converting certificate to DER format for MOK..."
	sudo openssl x509 -in /usr/src/kernel-keys/signing_key.x509 -outform DER \
		-out /usr/src/kernel-keys/signing_key.der
	sudo chmod 600 /usr/src/kernel-keys/signing_key.priv
	sudo chmod 644 /usr/src/kernel-keys/signing_key.x509
	sudo chmod 644 /usr/src/kernel-keys/signing_key.der
	sudo chown root:root /usr/src/kernel-keys/signing_key.*
	@echo "Keys generated successfully in both PEM and DER formats."
	@echo "Now run 'sudo make' to build and sign the module."

clean:
	make -C /lib/modules/$(shell uname -r)/build M=$(shell pwd) clean

load:
	@echo "Attempting to load $(TARGET_MODULE) module..."
	@if ! insmod ./$(TARGET_MODULE).ko 2>/dev/null; then \
		echo "Failed to load module. Checking for signature issues..."; \
		if dmesg | tail -5 | grep -q "Key was rejected\|signature"; then \
			echo "Module signature was rejected by kernel key service."; \
			echo ""; \
			echo "Solutions (choose one):"; \
			echo "1. Import signing key to kernel keyring:"; \
			echo "   sudo keyctl padd asymmetric \"\" %:.system_keyring < /usr/src/kernel-keys/signing_key.x509"; \
			echo ""; \
			echo "2. Disable signature enforcement temporarily:"; \
			echo "   sudo sysctl kernel.module_sig_enforce=0"; \
			echo "   then retry: make load"; \
			echo ""; \
			echo "3. Force load (bypass signature check):"; \
			echo "   make force-load"; \
			echo ""; \
			echo "4. Add to Machine Owner Key (MOK) for Secure Boot:"; \
			echo "   make mok-import"; \
			echo "   (requires reboot and MOK enrollment)"; \
		else \
			echo "Module load failed for other reasons. Check dmesg:"; \
			dmesg | tail -5; \
		fi; \
		exit 1; \
	else \
		echo "Module loaded successfully."; \
	fi

force-load:
	@echo "Force loading module (bypassing signature verification)..."
	@if [ "$$(id -u)" -ne 0 ]; then \
		echo "Force load requires root privileges. Run: sudo make force-load"; \
		exit 1; \
	fi
	@if grep -q "CONFIG_MODULE_SIG_FORCE=y" /boot/config-$$(uname -r) 2>/dev/null; then \
		echo "ERROR: Kernel has MODULE_SIG_FORCE=y. Cannot bypass signature check."; \
		echo "You must either:"; \
		echo "1. Import your signing key to the kernel keyring, or"; \
		echo "2. Boot with kernel parameter: module.sig_enforce=0"; \
		exit 1; \
	else \
		modprobe -f $(TARGET_MODULE) 2>/dev/null || \
		insmod -f ./$(TARGET_MODULE).ko 2>/dev/null || \
		(echo "Force load failed. Try: echo 0 > /proc/sys/kernel/modules_disabled" && \
		 sysctl kernel.module_sig_enforce=0 && \
		 insmod ./$(TARGET_MODULE).ko); \
	fi

import-key:
	@echo "Importing signing key to kernel keyring..."
	@if [ ! -f /usr/src/kernel-keys/signing_key.x509 ]; then \
		echo "Error: Signing key not found. Run 'make generate-keys' first."; \
		exit 1; \
	fi
	sudo keyctl padd asymmetric "" %:.system_keyring < /usr/src/kernel-keys/signing_key.x509
	@echo "Key imported successfully. Now try 'make load'"

mok-import:
	@echo "Importing signing key to Machine Owner Key (MOK) database..."
	@if [ ! -f /usr/src/kernel-keys/signing_key.der ]; then \
		echo "DER certificate not found. Generating it..."; \
		if [ ! -f /usr/src/kernel-keys/signing_key.x509 ]; then \
			echo "Error: No signing keys found. Run 'make generate-keys' first."; \
			exit 1; \
		fi; \
		sudo openssl x509 -in /usr/src/kernel-keys/signing_key.x509 -outform DER \
			-out /usr/src/kernel-keys/signing_key.der; \
		sudo chmod 644 /usr/src/kernel-keys/signing_key.der; \
		sudo chown root:root /usr/src/kernel-keys/signing_key.der; \
	fi
	sudo mokutil --import /usr/src/kernel-keys/signing_key.der
	@echo "MOK import scheduled. You must reboot and enroll the key when prompted."
	@echo "After reboot, the key will be trusted by Secure Boot."

unload:
	rmmod $(TARGET_MODULE).ko

install:
	mkdir -p /lib/modules/$(shell uname -r)/kernel/drivers/$(TARGET_MODULE)
	install -m 644  ./$(TARGET_MODULE).ko /lib/modules/$(shell uname -r)/kernel/drivers/$(TARGET_MODULE)
	install -m 644  ./11-$(TARGET_MODULE).rules /etc/udev/rules.d/
	install -m 755  ./$(TARGET_MODULE) /usr/bin/$(TARGET_MODULE)
	install -m 644  ./$(TARGET_MODULE).conf /etc/modules-load.d/
	depmod
	udevadm trigger
	@echo "Install Success."
	@echo ""
	@echo "NOTE: $(TARGET_MODULE) 3.x is DETERMINISTIC (reproducible) PRNG."
	@echo "      Seed it yourself (echo __SOME_NUMBER__ > /dev/srandom) or,"
	@echo "      (echo \$${RANDOM}\$${RANDOM}\$${RANDOM} > /dev/srandom) if you"
	@echo "      understand the risks and want a high speed PRNG."

install-insecure: install
	@echo ""
	@echo "############################################################"
	@echo "# WARNING: install-insecure links /dev/urandom to /dev/$(TARGET_MODULE),"
	@echo "# a DETERMINISTIC generator.  A one-time random seed is generated"
	@echo "# from /dev/urandom and stored in /etc/$(TARGET_MODULE).seed (mode 600)."
	@echo "#"
	@echo "# This is NOT suitable for production cryptographic keys, tokens or secrets."
	@echo "############################################################"
	@echo ""
	@if [ "$$(id -u)" -ne 0 ]; then \
		echo "install-insecure requires root.  Run: sudo make install-insecure"; \
		exit 1; \
	fi
	@if [ ! -c /dev/$(TARGET_MODULE) ]; then \
		echo "/dev/$(TARGET_MODULE) not present.  Run 'make load' first, then retry."; \
		exit 1; \
	fi
	@SEED=$$(od -A n -t u8 -N 8 /dev/urandom | tr -d ' '); \
	echo "$$SEED" > /etc/$(TARGET_MODULE).seed; \
	chmod 600 /etc/$(TARGET_MODULE).seed; \
	echo "$$SEED" > /dev/$(TARGET_MODULE); \
	/usr/bin/$(TARGET_MODULE) set; \
	echo "Random seed $$SEED saved to /etc/$(TARGET_MODULE).seed and applied to /dev/$(TARGET_MODULE)."

uninstall:
	rm -f /lib/modules/$(shell uname -r)/kernel/drivers/$(TARGET_MODULE)/$(TARGET_MODULE).ko
	rm -f /etc/udev/rules.d/11-$(TARGET_MODULE).rules
	rm -f /etc/modules-load.d/$(TARGET_MODULE).conf
	rm -f /etc/$(TARGET_MODULE).seed
	depmod
	rm -f /usr/bin/$(TARGET_MODULE)
	@test -c /dev/srandom|| echo "Reboot required to complete uninstall."
	@echo "If you ran install-insecure, restore the system PRNG with:"
	@echo "    sudo /usr/bin/srandom default"
	@echo "Uninstalled."
