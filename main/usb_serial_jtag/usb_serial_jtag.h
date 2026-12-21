/*************************************************************************
	> File Name: usb_serial_jtag.h
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Thu Jan 22 14:04:31 2026
 ************************************************************************/

#ifndef USB_SERIAL_JTAG_H
#define USB_SERIAL_JTAG_H
void usb_serial_jtag_init(void);
int usb_serial_jtag_send_byte(uint8_t *data, uint16_t d_size);
#endif // USB_SERIAL_JTAG_H
