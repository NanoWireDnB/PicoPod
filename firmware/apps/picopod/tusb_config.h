// TinyUSB configuration for the iPod emulation (device only, full speed).
// The iPod configuration is served by the application class driver (src/usb/usb_dev.c);
// TinyUSB's MSC driver serves the optional mass storage configuration #1.
#pragma once

#define CFG_TUSB_RHPORT0_MODE     (OPT_MODE_DEVICE | OPT_MODE_FULL_SPEED)
#define CFG_TUSB_OS               OPT_OS_PICO
#define CFG_TUD_ENDPOINT0_SIZE    64

#define CFG_TUD_CDC               0
#define CFG_TUD_MSC               1
#define CFG_TUD_HID               0
#define CFG_TUD_MIDI              0
#define CFG_TUD_VENDOR            0
#define CFG_TUD_AUDIO             0

#define CFG_TUD_MSC_EP_BUFSIZE    512
