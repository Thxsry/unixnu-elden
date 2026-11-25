// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

class IOService;

void elden_lcd_24b156_prepare();
void elden_lcd_24b156_activate(IOService *display);
void elden_lcd_24b156_cancel_start();
void elden_lcd_24b156_pm_observed(unsigned stage, int status, unsigned long ordinal);
