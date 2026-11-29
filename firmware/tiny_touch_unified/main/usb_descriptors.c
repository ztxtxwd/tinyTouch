#include "tusb.h"

#include <stdio.h>
#include <string.h>

#include "esp_mac.h"

#define USB_VID 0x303a
#define USB_PID 0x4001
#define USB_BCD 0x0200
// ESP32-S3 uses full-speed USB: bInterval is in 1 ms frames.
#define HID_POLL_INTERVAL_MS 1

#define ITF_NUM_CCID 0
#define ITF_NUM_HID 1
#define ITF_NUM_CDC 2
#define ITF_NUM_AUDIO 4
#define ITF_NUM_TOTAL_PIV 4
#define ITF_NUM_TOTAL 6

#define EPNUM_CCID_OUT 0x01
#define EPNUM_CCID_IN 0x81
#define EPNUM_HID 0x82
#define EPNUM_CDC_NOTIF 0x83
#define EPNUM_CDC_OUT 0x04
#define EPNUM_CDC_IN 0x84
// EP1 is unused in the HID-mode configuration (the vendor placeholder has no
// endpoints), so keep the audio endpoint on the lowest IN endpoint number.
#define EPNUM_AUDIO_IN 0x81
#define CCID_DESC_LEN (9 + 54 + 7 + 7)

// ESP32-S3 exposes four IN endpoints besides EP0. The PIV configuration uses
// all of them (CCID, HID, CDC notification, CDC data), so the UAC2 microphone
// is only present in the HID-mode configuration, which uses three.
#define AUDIO_EP_SIZE TUD_AUDIO_EP_SIZE(48000, 2, 1)
#define AUDIO_DESC_LEN TUD_AUDIO_MIC_ONE_CH_DESC_LEN
#define PIV_CONFIG_LEN \
  (TUD_CONFIG_DESC_LEN + CCID_DESC_LEN + TUD_HID_DESC_LEN + TUD_CDC_DESC_LEN)
#define IDLE_CONFIG_LEN \
  (TUD_CONFIG_DESC_LEN + 9 + TUD_HID_DESC_LEN + TUD_CDC_DESC_LEN + AUDIO_DESC_LEN)
#define CONFIG_TOTAL_LEN \
  (IDLE_CONFIG_LEN > PIV_CONFIG_LEN ? IDLE_CONFIG_LEN : PIV_CONFIG_LEN)

uint8_t const tiny_touch_hid_report_descriptor[] = {
  TUD_HID_REPORT_DESC_KEYBOARD()
};

const tusb_desc_device_t tiny_touch_device_descriptor = {
  .bLength = sizeof(tusb_desc_device_t),
  .bDescriptorType = TUSB_DESC_DEVICE,
  .bcdUSB = USB_BCD,
  // The HID-mode configuration carries an IAD for the UAC2 microphone.
  // USB requires IAD-bearing composite devices to advertise this triple.
  .bDeviceClass = TUSB_CLASS_MISC,
  .bDeviceSubClass = MISC_SUBCLASS_COMMON,
  .bDeviceProtocol = MISC_PROTOCOL_IAD,
  .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
  .idVendor = USB_VID,
  .idProduct = USB_PID,
  .bcdDevice = 0x0100,
  .iManufacturer = 0x01,
  .iProduct = 0x02,
  .iSerialNumber = 0x03,
  .bNumConfigurations = 0x01,
};

static const uint8_t piv_configuration[] = {
  TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL_PIV, 0, PIV_CONFIG_LEN,
                        TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),

  9, TUSB_DESC_INTERFACE, ITF_NUM_CCID, 0, 2, 0x0b, 0x00, 0x00, 0,

  54, 0x21,
  0x10, 0x01,
  0x00,
  0x07,
  0x02, 0x00, 0x00, 0x00,
  0x80, 0x25, 0x00, 0x00,
  0x80, 0x25, 0x00, 0x00,
  0x00,
  0x80, 0x25, 0x00, 0x00,
  0x80, 0x25, 0x00, 0x00,
  0x00,
  0xfe, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00,
  0x3e, 0x00, 0x02, 0x00,
  0x00, 0x08, 0x00, 0x00,
  0x00,
  0x00,
  0x00, 0x00,
  0x00,
  0x01,

  7, TUSB_DESC_ENDPOINT, EPNUM_CCID_OUT, TUSB_XFER_BULK, 64, 0x00, 0,
  7, TUSB_DESC_ENDPOINT, EPNUM_CCID_IN, TUSB_XFER_BULK, 64, 0x00, 0,
  TUD_HID_DESCRIPTOR(ITF_NUM_HID, 0, HID_ITF_PROTOCOL_KEYBOARD,
                     sizeof(tiny_touch_hid_report_descriptor), EPNUM_HID, 8, HID_POLL_INTERVAL_MS),

  TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 0, EPNUM_CDC_NOTIF, 8,
                     EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),
};

// Reserve interface 0 so HID and CDC keep their interface numbers across a
// reconnect. This empty vendor interface advertises no smart-card capability.
static const uint8_t idle_configuration[] = {
  TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, IDLE_CONFIG_LEN,
      TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  9, TUSB_DESC_INTERFACE, ITF_NUM_CCID, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  TUD_HID_DESCRIPTOR(ITF_NUM_HID, 0, HID_ITF_PROTOCOL_KEYBOARD,
      sizeof(tiny_touch_hid_report_descriptor), EPNUM_HID, 8, HID_POLL_INTERVAL_MS),
  TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 0, EPNUM_CDC_NOTIF, 8,
      EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),
  TUD_AUDIO_MIC_ONE_CH_DESCRIPTOR(ITF_NUM_AUDIO, 0, 2, 16,
      EPNUM_AUDIO_IN, AUDIO_EP_SIZE),
};

// esp_tinyusb retains this pointer. Replace its contents only while detached,
// on the USB task, so a descriptor transfer cannot race the change.
uint8_t tiny_touch_configuration_descriptor[CONFIG_TOTAL_LEN];

void tiny_touch_set_piv_descriptor(bool exposed) {
  memset(tiny_touch_configuration_descriptor, 0, CONFIG_TOTAL_LEN);
  memcpy(tiny_touch_configuration_descriptor,
         exposed ? piv_configuration : idle_configuration,
         exposed ? sizeof(piv_configuration) : sizeof(idle_configuration));
}

static char tiny_touch_serial[20] = "TT-PIV-PROTOTYPE";

char const *tiny_touch_string_descriptors[] = {
  (const char[]){0x09, 0x04},
  "tinyTouch",
  "tinyTouch",
  tiny_touch_serial,
};

const int tiny_touch_string_descriptor_count =
  sizeof(tiny_touch_string_descriptors) / sizeof(tiny_touch_string_descriptors[0]);

void tiny_touch_init_serial(void) {
  uint8_t mac[6];
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return;
  snprintf(tiny_touch_serial, sizeof(tiny_touch_serial), "TT-%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}
