// menu.h: Ctrl+Shift+M Dear ImGui overlay interface.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void menu_register(void);
void menu_present(void *swapchain, void *queue);
int  menu_is_open(void);

#ifdef __cplusplus
}
#endif
