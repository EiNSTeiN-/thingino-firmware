TC25_COMPANION_SITE = $(BR2_EXTERNAL_THINGINO_PATH)/package/tc25-companion
TC25_COMPANION_SITE_METHOD = local

define TC25_COMPANION_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -pthread -o $(@D)/tc25-companion \
		$(@D)/files/tc25-companion.c $(@D)/files/tc25-modem.c $(TARGET_LDFLAGS)
endef

define TC25_COMPANION_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/tc25-companion $(TARGET_DIR)/usr/sbin/tc25-companion
	$(INSTALL) -D -m 0755 $(@D)/files/tc25-wifi $(TARGET_DIR)/usr/sbin/tc25-wifi
	$(INSTALL) -D -m 0755 $(@D)/files/S07tc25-reset-button $(TARGET_DIR)/etc/init.d/S07tc25-reset-button
	$(INSTALL) -D -m 0755 $(@D)/files/S38tc25-companion $(TARGET_DIR)/etc/init.d/S38tc25-companion
endef

$(eval $(generic-package))
