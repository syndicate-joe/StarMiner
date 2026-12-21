/*************************************************************************
	> File Name: gatt_service.h
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Wed Jan  7 11:31:54 2026
 ************************************************************************/


#ifndef GATT_SERVICE_H
#define GATT_SERVICE_H

void gatt_service_init(void *pvParameters, bool s_ble_pair);
void gatt_service_deinit(void);
#endif // GATT_SERVICE_H
