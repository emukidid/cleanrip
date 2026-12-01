/**
 * CleanRip - main.c
 * Copyright (C) 2010-2026 emu_kidid
 *
 * Main driving code behind the disc ripper
 *
 * CleanRip homepage: https://github.com/emukidid/cleanrip
 * email address: emukidid@gmail.com
 *
 *
 * This program is free software; you can redistribute it and/
 * or modify it under the terms of the GNU General Public Li-
 * cence as published by the Free Software Foundation; either
 * version 2 of the Licence, or any later version.
 *
 * This program is distributed in the hope that it will be use-
 * ful, but WITHOUT ANY WARRANTY; without even the implied war-
 * ranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public Licence for more details.
 *
 **/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gccore.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>
#include <malloc.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <sys/statvfs.h>
#include <fat.h>
#include <ogc/timesupp.h>
#include <ogc/machine/processor.h>
#include "FrameBufferMagic.h"
#include "IPLFontWrite.h"
#include "ios.h"
#include "gc_dvd.h"
#include "verify.h"
#include "datel.h"
#include "main.h"
#include "crc32.h"
#include "sha1.h"
#include "md5.h"
#include "m2loader/m2loader.h"

#define DEFAULT_FIFO_SIZE    (256*1024)//(64*1024) minimum

#ifdef HW_RVL
#include <ogc/usbstorage.h>
#include <sdcard/wiisd_io.h>
#include <wiiuse/wpad.h>
#endif

#include <ntfs.h>
static ntfs_md *mounts = NULL;

#ifdef HW_RVL
static DISC_INTERFACE* sdcard = &__io_wiisd;
static DISC_INTERFACE* usb = &__io_usbstorage;
enum {
	TYPE_USB = 0,
	TYPE_SD,
	TYPE_READONLY
};
#endif
#ifdef HW_DOL
#include <sdcard/gcsd.h>
#include <sdcard/card_cmn.h>
#include <sdcard/card_io.h>
static int sdcard_slot = 0;
static DISC_INTERFACE* sdcard = NULL;
static DISC_INTERFACE* m2loader = &__io_m2ldr;
enum {
	TYPE_SD = 0,
	TYPE_M2LOADER,
	TYPE_READONLY
};
#endif

static int selected_device = 0;
static int selected_device_for_logs = 0;
static int calcChecksums = 0;
static int dumpCounter = 0;
static int ignoreReadErrors = 0;
static char gameName[32];
static char internalName[512];
static char mountPath[512];
static char dumpPath[1024];
static char wpadNeedScan = 0;
static char padNeedScan = 0;
int print_usb = 0;
int shutdown = 0;
int whichfb = 0;
int isDumping = 0;
u32 iosversion = -1;
int verify_type_in_use = 0;
GXRModeObj *vmode = NULL;
u32 *xfb[2] = { NULL, NULL };
int options_map[8] = { 0, 0, 0, 0, CHUNK_MAX, 0, 0, 0 };
int newProgressDisplay = 1;

enum {
	MSG_SETFILE,
	MSG_WRITE,
	MSG_FLUSH,
};

typedef union _writer_msg {
	struct {
		int command;
		void* data;
		u32 length;
		mqbox_t ret_box;
	};
	uint8_t pad[32]; // pad to 32 bytes for alignment
} writer_msg;

static void* writer_thread(void* _msgq) {
	FILE* fp = NULL;
	mqbox_t msgq = (mqbox_t)_msgq;
	writer_msg* msg;

	// stupid libogc returns TRUE even if the message queue gets destroyed while waiting
	while (MQ_Receive(msgq, (mqmsg_t*)&msg, MQ_MSG_BLOCK)==TRUE && msg) {
		switch (msg->command) {
			case MSG_SETFILE:
				fp = (FILE*)msg->data;
				break;
			case MSG_WRITE:
				if(selected_device != TYPE_READONLY) {
					if (fp && fwrite(msg->data, msg->length, 1, fp)!=1) {
						// write error, signal it by pushing a NULL message to the front
						MQ_Jam(msg->ret_box, (mqmsg_t)NULL, MQ_MSG_BLOCK);
						return NULL;
					}
				}
				// release the block so it can be reused
				MQ_Send(msg->ret_box, (mqmsg_t)msg, MQ_MSG_BLOCK);
				break;
			case MSG_FLUSH:
				*(vu32*)msg->data = 1;
				break;
		}
	}

	return msg;
}


void print_gecko(const char* fmt, ...)
{
	if(print_usb) {
		char tempstr[2048];
		va_list arglist;
		va_start(arglist, fmt);
		vsprintf(tempstr, fmt, arglist);
		va_end(arglist);
		usb_sendbuffer_safe(1,tempstr,strlen(tempstr));
	}
}


void check_exit_status() {
#ifdef HW_DOL
	if(shutdown == 1 || shutdown == 2)
		exit(0);
#endif
#ifdef HW_RVL
	if (shutdown == 1) { // Power off System
		SYS_ResetSystem(SYS_POWEROFF, 0, FALSE);
	}
	if (shutdown == 2) { // Return to HBC/whatever
		exit(0);
	}
#endif
}

#ifdef HW_RVL
u32 get_wii_buttons_pressed(u32 buttons) {
	WPADData *wiiPad;
	if (wpadNeedScan) {
		WPAD_ScanPads();
		wpadNeedScan = 0;
	}
	wiiPad = WPAD_Data(0);

	if (wiiPad->btns_h & WPAD_BUTTON_B) {
		buttons |= PAD_BUTTON_B;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_A) {
		buttons |= PAD_BUTTON_A;
	}
	
	if (wiiPad->btns_h & WPAD_BUTTON_1) {
		buttons |= PAD_BUTTON_Y;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_LEFT) {
		buttons |= PAD_BUTTON_LEFT;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_RIGHT) {
		buttons |= PAD_BUTTON_RIGHT;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_UP) {
		buttons |= PAD_BUTTON_UP;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_DOWN) {
		buttons |= PAD_BUTTON_DOWN;
	}

	if (wiiPad->btns_h & WPAD_BUTTON_HOME) {
		shutdown = 2;
	}
	return buttons;
}
#endif

u32 get_buttons_pressed() {
	u32 buttons = 0;

	if (padNeedScan) {
		PAD_ScanPads();
		padNeedScan = 0;
	}

#ifdef HW_RVL
	buttons = get_wii_buttons_pressed(buttons);
#endif

	u16 gcPad = PAD_ButtonsDown(0);

	if (gcPad & PAD_BUTTON_B) {
		buttons |= PAD_BUTTON_B;
	}
	
	if (gcPad & PAD_BUTTON_Y) {
		buttons |= PAD_BUTTON_Y;
	}

	if (gcPad & PAD_BUTTON_A) {
		buttons |= PAD_BUTTON_A;
	}

	if (gcPad & PAD_BUTTON_LEFT) {
		buttons |= PAD_BUTTON_LEFT;
	}

	if (gcPad & PAD_BUTTON_RIGHT) {
		buttons |= PAD_BUTTON_RIGHT;
	}

	if (gcPad & PAD_BUTTON_UP) {
		buttons |= PAD_BUTTON_UP;
	}

	if (gcPad & PAD_BUTTON_DOWN) {
		buttons |= PAD_BUTTON_DOWN;
	}

	if (gcPad & PAD_TRIGGER_Z) {
		shutdown = 2;
	}
	check_exit_status();
	return buttons;
}

void wait_press_A(char* text) {
	// Draw the A button
	WriteFont(210, 315, "Press");
	DrawAButton(285, 310);
	WriteFont(330, 315, text);
	DrawFrameFinish();
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (!(get_buttons_pressed() & PAD_BUTTON_A));
}

void wait_press_A_exit_B(bool tryAgain) {
	// Draw the A and B buttons
	DrawAButton(195, 310);
	DrawBButton(390, 310);
	WriteFont(120, 315, "Press");
	WriteFont(235, 315, tryAgain ? "to retry" : "to continue");
	WriteFont(435, 315, "to exit");
	DrawFrameFinish();
	while ((get_buttons_pressed() & (PAD_BUTTON_A | PAD_BUTTON_B)));
	while (1) {
		while (!(get_buttons_pressed() & (PAD_BUTTON_A | PAD_BUTTON_B)));
		if (get_buttons_pressed() & PAD_BUTTON_A) {
			break;
		}
		else if (get_buttons_pressed() & PAD_BUTTON_B) {
			print_gecko("Exit\r\n");
			exit(0);
		}
	}
}

static void InvalidatePADS(u32 retrace) {
	padNeedScan = wpadNeedScan = 1;
}

void ShutdownWii() {
	shutdown = 1;
}

/* start up the GameCube/Wii */
static void Initialise() {
#ifdef HW_RVL
	disable_ahbprot();
#endif
	// Initialise the video system
	VIDEO_Init();

	// This function initialises the attached controllers
	PAD_Init();
#ifdef HW_RVL
	CONF_Init();
	WPAD_Init();
	WPAD_SetIdleTimeout(120);
	WPAD_SetPowerButtonCallback((WPADShutdownCallback) ShutdownWii);
	SYS_SetPowerCallback(ShutdownWii);
#endif

	vmode = VIDEO_GetPreferredMode(NULL);
	VIDEO_Configure(vmode);
	xfb[0] = (u32 *) MEM_K0_TO_K1(SYS_AllocateFramebuffer(vmode));
	xfb[1] = (u32 *) MEM_K0_TO_K1(SYS_AllocateFramebuffer(vmode));
	VIDEO_ClearFrameBuffer(vmode, xfb[0], COLOR_BLACK);
	VIDEO_ClearFrameBuffer(vmode, xfb[1], COLOR_BLACK);
	VIDEO_SetNextFramebuffer(xfb[0]);
	VIDEO_SetPostRetraceCallback(InvalidatePADS);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitForFlush();

	// setup the fifo and then init GX
	void *gp_fifo = NULL;
	gp_fifo = MEM_K0_TO_K1 (memalign (32, DEFAULT_FIFO_SIZE));
	memset (gp_fifo, 0, DEFAULT_FIFO_SIZE);
	GX_Init (gp_fifo, DEFAULT_FIFO_SIZE);
	GX_CopyDisp (xfb[0], GX_TRUE); // This clears the efb
	GX_CopyDisp (xfb[0], GX_TRUE); // This clears the xfb

	init_font();
	init_textures();
	whichfb = 0;
}

#ifdef HW_RVL
/* FindIOS - borrwed from Tantric */
static int FindIOS(u32 ios) {
	s32 ret;
	u32 n;

	u64 *titles = NULL;
	u32 num_titles = 0;

	ret = ES_GetNumTitles(&num_titles);
	if (ret < 0)
		return 0;

	if (num_titles < 1)
		return 0;

	titles = (u64 *) memalign(32, num_titles * sizeof(u64) + 32);
	if (!titles)
		return 0;

	ret = ES_GetTitles(titles, num_titles);
	if (ret < 0) {
		free(titles);
		return 0;
	}

	for (n = 0; n < num_titles; n++) {
		if ((titles[n] & 0xFFFFFFFF) == ios) {
			free(titles);
			return 1;
		}
	}
	free(titles);
	return 0;
}

/* check for AHBPROT & IOS58 */
static void hardware_checks() {
	if (!(AHBPROT_DISABLED || is_dolphin())) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(190, "AHBPROT check failed");
		WriteCentre(255, "Please install the latest HBC");
		WriteCentre(280, "Check the FAQ for more info");
		wait_press_A("to exit");
		exit(0);
	}

	int ios58exists = FindIOS(58);
	print_gecko("IOS 58 Exists: %s\r\n", ios58exists ? "YES":"NO");
	if (ios58exists && iosversion != 58) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(190, "IOS Version check failed");
		WriteCentre(255, "IOS58 exists but is not in use");
		WriteCentre(280, "Loading IOS58 for USB 2.0 speeds");
		sleep(1);
		WPAD_Shutdown(); // Shut down Wii Remote input (WPAD)
		IOS_ReloadIOS(58);
		iosversion = 58;
		disable_ahbprot(); // We must also re-run the IOS exploit, as reloading IOS re-enables AHBPROT.
		WPAD_Init(); // Reinit WPAD
		wait_press_A("to continue");
		
	}
	if (!ios58exists) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(190, "IOS Version check failed");
		WriteCentre(255, "Please install IOS58");
		WriteCentre(280, "Dumping to USB will be SLOW!");
		wait_press_A_exit_B(false);
	}
}
#endif

/* show the disclaimer */
static void show_disclaimer() {
	DrawFrameStart();
	DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
	WriteCentre(190, "Disclaimer");
	WriteCentre(230, "The author is not responsible for any");
	WriteCentre(255, "damage or wear that could occur to any");
	WriteCentre(280, "devices used with this program");
	DrawFrameFinish();

	DrawFrameStart();
	DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
	WriteCentre(190, "Disclaimer");
	WriteCentre(230, "The author is not responsible for any");
	WriteCentre(255, "damage or wear that could occur to any");
	WriteCentre(280, "devices used with this program");
	sleep(5);
	wait_press_A_exit_B(false);
}

/* Initialise the dvd drive + disc */
static int initialise_dvd() {
	DrawFrameStart();
	DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
#ifdef HW_DOL
	WriteCentre(255, "Insert a GameCube DVD Disc");
#else
	WriteCentre(255, "Insert a GC/Wii DVD Disc");
#endif
	wait_press_A_exit_B(false);

	DrawFrameStart();
	DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
	WriteCentre(255, "Initialising Disc ...");
	DrawFrameFinish();
#ifdef HW_DOL
	dvd_set_nr_mode(0);
#endif
	int ret = init_dvd();

#ifdef HW_DOL
	// A disc that is present but fails to initialise could be an NR disc
	u32 err = dvd_get_error();
	if (ret != 0 && (err >> 24) != 1 && (err & 0xFFFFFF) != 0x023A00
		&& DrawYesNoDialog("Disc could not be initialised",
						   "Is this an NR (dev/proto/beta) disc?")) {
		dvd_set_nr_mode(1);
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(255, "Initialising NR Disc ...");
		DrawFrameFinish();
		ret = init_dvd();
		if (ret != 0) {
			DrawFrameStart();
			DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
			if (ret == NR_UNSUPPORTED_DRIVE) {
				WriteCentre(255, "NR discs are not supported on this drive");
			} else {
				u32 progress, state;
				print_gecko("NR disc init failed %i %08X\r\n", ret, dvd_get_error());
				WriteCentre(205, "Failed to initialise NR disc");
				WriteCentre(230, dvd_error_str());
				dvd_get_nr_debug(&progress, &state);
				sprintf(txtbuffer, "Drive state %08X %08X", progress, state);
				WriteCentre(255, txtbuffer);
				print_gecko("NR drive state %08X %08X\r\n", progress, state);
			}
			dvd_set_nr_mode(0);
			wait_press_A("to continue");
			ret = NO_DISC;
		}
		else {
			dvd_set_nr_verify(DrawYesNoDialog("Enable read error detection?",
											  "(doubles the time taken, recommended)"));
		}
	}
#endif

	if (ret == NO_DISC) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(255, "No disc detected");
		print_gecko("No disc detected\r\n");
		DrawFrameFinish();
		sleep(3);
	}
	return ret;
}

#ifdef HW_DOL
int select_sd_gecko_slot() {
	int slot = 0;
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(255, "Please select SD location");
		DrawSelectableButton(100, 310, -1, 340, "Slot A", slot == 0 ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(240, 310, -1, 340, "Slot B", slot == 1 ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(380, 310, -1, 340, "SD2SP2", slot == 2 ? B_SELECTED : B_NOSELECT, -1);
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
		u32 btns = get_buttons_pressed();
		if (btns & PAD_BUTTON_RIGHT) {
			slot++;
			if (slot > 2) slot = 0;
		}
		if (btns & PAD_BUTTON_LEFT) {
			slot--;
			if (slot < 0) slot = 2;
		}
		if (btns & PAD_BUTTON_A)
			break;
		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A));

	return slot;
}

DISC_INTERFACE* get_sd_card_handler(int slot) {
	switch (slot) {
		case 1:
			return get_io_gcsdb();
		case 2:
			return get_io_gcsd2();
		default: /* Also handles case 0 */
			return get_io_gcsda();
	}
}
#endif

/* Initialise the device (for dumping / for logs)*/
static int initialise_device(int fs, int* select_ptr) {
	int ret = 0;

	DrawFrameStart();
	DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
	if (*select_ptr == TYPE_SD) {
#ifdef HW_DOL
		sdcard_slot = select_sd_gecko_slot();
		sdcard = get_sd_card_handler(sdcard_slot);

		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
#endif
		WriteCentre(255, "Insert a SD FAT/NTFS formatted device");
	}
#ifdef HW_DOL
	else if (*select_ptr == TYPE_M2LOADER) {
		WriteCentre(255, "Insert a M.2 FAT/NTFS formatted device");
	}
#else
	else if (*select_ptr == TYPE_USB) {
		WriteCentre(255, "Insert a USB FAT/NTFS formatted device");
	}
#endif
	wait_press_A_exit_B(false);

	if (fs == TYPE_FAT) {
		switch (*select_ptr) {
			case TYPE_SD:
				ret = fatMountSimple("fat", sdcard);
				break;
#ifdef HW_DOL
			case TYPE_M2LOADER:
				ret = fatMountSimple("fat", m2loader);
				break;
#else
			case TYPE_USB:
				ret = fatMountSimple("fat", usb);
				break;
#endif
		}
		if (ret != 1) {
			DrawFrameStart();
			DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
			sprintf(txtbuffer, "Error Mounting Device [%08X]", ret);
			WriteCentre(255, txtbuffer);
			wait_press_A_exit_B(true);
		}
		sprintf(&mountPath[0], "fat:/");
	}
	else if (fs == TYPE_NTFS) {
		int mountCount = 0;
		switch (*select_ptr) {
			case TYPE_SD:
				mountCount = ntfsMountDevice(sdcard, &mounts, NTFS_DEFAULT | NTFS_RECOVER);
				break;
#ifdef HW_DOL
			case TYPE_M2LOADER:
				mountCount = ntfsMountDevice(m2loader, &mounts, NTFS_DEFAULT | NTFS_RECOVER);
				break;
#else
			case TYPE_USB:
				mountCount = ntfsMountDevice(usb, &mounts, NTFS_DEFAULT | NTFS_RECOVER);
				break;
#endif
		}

		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		if (!mountCount || mountCount == -1) {
			if (mountCount == -1) {
				sprintf(txtbuffer, "Error whilst mounting devices (%i)", errno);
			} else {
				sprintf(txtbuffer, "No NTFS volume(s) were found or mounted");
			}
			WriteCentre(255, txtbuffer);
			wait_press_A_exit_B(true);
		} else {
			sprintf(txtbuffer, "%s Mounted", ntfsGetVolumeName(mounts[0].name));
			WriteCentre(230, txtbuffer);
			sprintf(txtbuffer, "%i NTFS volume(s) mounted!", mountCount);
			WriteCentre(255, txtbuffer);
			wait_press_A("to continue");
			sprintf(&mountPath[0], "%s:/", mounts[0].name);
			ret = 1;
		}
	}
	return ret;
}

/* identify whether this disc is a Gamecube or Wii disc */
static int identify_disc() {
	char readbuf[2048] __attribute__((aligned(32)));

	memset(&internalName[0],0,512);
	// Read the header
	DVD_LowRead64(readbuf, 2048, 0ULL);
	if (readbuf[0]) {
		strncpy(&gameName[0], readbuf, 6);
		gameName[6] = 0;
		// Multi Disc identifier support
		if (readbuf[6]) {
			size_t lastPos = strlen(gameName);
			sprintf(&gameName[lastPos], "-disc%i", (readbuf[6]) + 1);
		}
		strncpy(&internalName[0],&readbuf[32],512);
		internalName[511] = '\0';
	} else {
		sprintf(&gameName[0], "disc%i", dumpCounter);
	}
	if ((*(volatile u32*)(readbuf + 0x1C)) == NGC_MAGIC) {
		print_gecko("NGC disc\r\n");
		return IS_NGC_DISC;
	}
	if ((*(volatile u32*)(readbuf + 0x18)) == WII_MAGIC) {
		print_gecko("Wii disc\r\n");
		return IS_WII_DISC;
	}
	else {
		print_gecko("Unkown disc\r\n");
		return IS_UNK_DISC;
	}
}

const char* const get_game_name() {
	return gameName;
}

/* the user must specify the disc type */
static int force_disc() {
	int type = IS_NGC_DISC;
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(190, "Failed to detect the disc type");
		WriteCentre(255, "Please select the correct type");
		DrawSelectableButton(100, 310, -1, 340, "Gamecube", (type
				== IS_NGC_DISC) ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(380, 310, -1, 340, "Wii",
				(type == IS_WII_DISC) ? B_SELECTED : B_NOSELECT, -1);
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)))
			;
		u32 btns = get_buttons_pressed();
		if (btns & PAD_BUTTON_RIGHT)
			type ^= 1;
		if (btns & PAD_BUTTON_LEFT)
			type ^= 1;
		if (btns & PAD_BUTTON_A)
			break;
		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)))
			;
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A))
		;
	return type;
}

/*
 Detect if a dual-layer disc was inserted by checking if reading from sectors
 on the second layer is succesful or not. Returns the correct disc size.
*/
int detect_duallayer_disc() {
	char *readBuf = (char*)memalign(32,64);
	int ret = WII_D1_SIZE;
	uint64_t offset = (uint64_t)WII_D1_SIZE << 11;
	if (DVD_LowRead64(readBuf, 64, offset) == 0) {
		ret = WII_D5_SIZE;
	}
	offset = (uint64_t)WII_D5_SIZE << 11;//offsetToSecondLayer
	if (DVD_LowRead64(readBuf, 64, offset) == 0) {
		ret = WII_D9_SIZE;
	}
	free(readBuf);

	print_gecko("Detect: %s\r\n", (ret == WII_D1_SIZE) ? "Wii mini DVD size"
		: (ret == WII_D5_SIZE) ? "Wii Single Layer"
		: "Wii Dual Layer");

	return ret;
}

/* the user must specify the device type */
void select_device_type(int* select_ptr, bool logDevice) {
	*select_ptr = 0;
	
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		char *msg = !logDevice ? "Please select the device to write disc data to" 
					: "Select a device for BCA/verification to use";
		WriteFontStyled(320, 255, msg, 0.85f, true, defaultColor);
#ifdef HW_DOL
		DrawSelectableButton(90, 310, -1, 340, "SD Card",
				(*select_ptr == TYPE_SD) ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(225, 310, -1, 340, "M.2 Loader",
				(*select_ptr == TYPE_M2LOADER) ? B_SELECTED : B_NOSELECT, -1);
		if(*select_ptr == TYPE_SD) {
			WriteFontStyled(320, logDevice ? 410 : 370, "SD Cards are supported via devices such as:", 0.65f, true, defaultColor);
			WriteFontStyled(320, logDevice ? 430 : 390, "SD Gecko, SD2SP2, GC2SD, FlipperMCE / GCMCE", 0.65f, true, defaultColor);
		}
#endif
#ifdef HW_RVL
		DrawSelectableButton(100, 310, -1, 340, "USB",
				(*select_ptr == TYPE_USB) ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(210, 310, -1, 340, "Front SD",
				(*select_ptr == TYPE_SD) ? B_SELECTED : B_NOSELECT, -1);
#endif
		DrawSelectableButton(390, 310, -1, 340, logDevice ? "None" : "Read Only",
				(*select_ptr == TYPE_READONLY) ? B_SELECTED : B_NOSELECT, -1);
		if(*select_ptr == TYPE_READONLY) {
			if(!logDevice) {
				WriteFontStyled(320, 370, "Reads a disc from start to end,", 0.65f, true, defaultColor);
				WriteFontStyled(320, 390, "and verifies it against an internal checksum list.", 0.65f, true, defaultColor);
			}
		}
		if(logDevice) {
			WriteFontStyled(320, 370, "The selected device will be used for:", 0.65f, true, defaultColor);
			WriteFontStyled(320, 390, "BCA/verification log writing & redump DAT sourcing.", 0.65f, true, defaultColor);
		}
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
		u32 btns = get_buttons_pressed();

		if (btns & PAD_BUTTON_RIGHT)
			*select_ptr = *select_ptr == 2 ? 0 : (*select_ptr+1);
		if (btns & PAD_BUTTON_LEFT)
			*select_ptr = *select_ptr == 0 ? 2 : (*select_ptr-1);

		if (btns & PAD_BUTTON_A)
			break;

		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A));
}

/* the user must specify the file system type */
int filesystem_type() {
	int type = TYPE_FAT;
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(255, "Please select the filesystem type");
		DrawSelectableButton(100, 310, -1, 340, "FAT",
				(type == TYPE_FAT) ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton(380, 310, -1, 340, "NTFS",
				(type == TYPE_NTFS) ? B_SELECTED : B_NOSELECT, -1);
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
		u32 btns = get_buttons_pressed();
		if (btns & PAD_BUTTON_RIGHT)
			type ^= 1;
		if (btns & PAD_BUTTON_LEFT)
			type ^= 1;
		if (btns & PAD_BUTTON_A)
			break;
		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT
				| PAD_BUTTON_B | PAD_BUTTON_A)));
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	return type;
}

char *getDualLayerOption() {
	int opt = options_map[WII_DUAL_LAYER];
	if (opt == AUTO_DETECT)
		return "Auto";
	else if (opt == SINGLE_MINI)
		return "1.4GB";
	else if (opt == SINGLE_LAYER)
		return "4.4GB";
	else if (opt == DUAL_LAYER)
		return "8GB";
	return 0;
}

char *getChunkSizeOption() {
	int opt = options_map[WII_CHUNK_SIZE];
	if (opt == CHUNK_1GB)
		return "1GB";
	else if (opt == CHUNK_2GB)
		return "2GB";
	else if (opt == CHUNK_3GB)
		return "3GB";
	else if (opt == CHUNK_MAX)
		return "Max";
	return 0;
}

int getMaxPos(int option_pos) {
	switch (option_pos) {
	case WII_DUAL_LAYER:
		return DUAL_DELIM;
	case WII_CHUNK_SIZE:
		return CHUNK_DELIM;
	}
	return 0;
}

void toggleOption(int option_pos, int dir) {
	int max = getMaxPos(option_pos);
	if (options_map[option_pos] + dir >= max) {
		options_map[option_pos] = 0;
	} else if (options_map[option_pos] + dir < 0) {
		options_map[option_pos] = max - 1;
	} else {
		options_map[option_pos] += dir;
	}
}

static void get_settings(int disc_type) {
	int currentSettingPos = 0, maxSettingPos =
			((disc_type == IS_WII_DISC) ? MAX_WII_OPTIONS : MAX_NGC_OPTIONS) -1;

	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		DrawEmptyBox(75, 120, vmode->fbWidth - 78, 400, COLOR_BLACK);
		sprintf(txtbuffer, "%s Disc Ripper Setup:",
				disc_type == IS_WII_DISC ? "Wii" : "Gamecube");
		WriteCentre(130, txtbuffer);

		// Wii Settings
		if (disc_type == IS_WII_DISC) {
			WriteFont(80, 160 + (32 * 1), "Dump Size");
			DrawSelectableButton(vmode->fbWidth - 220, 160 + (32 * 1), -1, 160 + (32 * 1) + 30, getDualLayerOption(), (!currentSettingPos) ? B_SELECTED : B_NOSELECT, -1);
			WriteFont(80, 160 + (32 * 2), "Chunk Size");
			DrawSelectableButton(vmode->fbWidth - 220, 160 + (32 * 2), -1, 160 + (32 * 2) + 30, getChunkSizeOption(), (currentSettingPos == 1) ? B_SELECTED : B_NOSELECT, -1);
		}
		WriteCentre(370,"Press  A  to continue");
		DrawAButton(265,360);
		DrawFrameFinish();

		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A | PAD_BUTTON_UP | PAD_BUTTON_DOWN)));
		u32 btns = get_buttons_pressed();
		if(btns & PAD_BUTTON_RIGHT) {
			toggleOption(currentSettingPos+((disc_type == IS_WII_DISC)?MAX_NGC_OPTIONS:0), 1);
		}
		if(btns & PAD_BUTTON_LEFT) {
			toggleOption(currentSettingPos+((disc_type == IS_WII_DISC)?MAX_NGC_OPTIONS:0), -1);
		}
		if(btns & PAD_BUTTON_UP) {
			currentSettingPos = (currentSettingPos>0) ? (currentSettingPos-1):maxSettingPos;
		}
		if(btns & PAD_BUTTON_DOWN) {
			currentSettingPos = (currentSettingPos<maxSettingPos) ? (currentSettingPos+1):0;
		}
		if(btns & PAD_BUTTON_A) {
			break;
		}
		while (get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A | PAD_BUTTON_UP | PAD_BUTTON_DOWN));
	}
	while(get_buttons_pressed() & PAD_BUTTON_B);
}

static void create_dir(char *path) {
	struct stat st;
	if (mkdir(path, 0755) != 0
		&& (errno != EEXIST || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(230, "Failed to create directory:");
		WriteCentre(255, path);
		WriteCentre(315, "Exiting in 5 seconds");
		DrawFrameFinish();
		sleep(5);
		exit(0);
	}
}

static void sanitize_dir_name(char *name) {
	for (int i = 0; name[i]; i++) {
		if ((unsigned char)name[i] < 32 || strchr("/\\:*?\"<>|", name[i])) {
			name[i] = '_';
		}
	}
	size_t len = strlen(name);
	while (len && (name[len-1] == ' ' || name[len-1] == '.')) {
		name[--len] = 0;
	}
}

static char *get_cleanrip_dir() {
	static char path[600];
	sprintf(path, "%scleanrip", &mountPath[0]);
	create_dir(path);
	strcat(path, "/");
	return path;
}

static void empty_dir(const char *path) {
	DIR *dir = opendir(path);
	if (!dir) {
		return;
	}
	char entryPath[1280];
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) {
			continue;
		}
		snprintf(entryPath, sizeof(entryPath), "%s/%s", path, ent->d_name);
		struct stat st;
		// just files
		if (stat(entryPath, &st) == 0 && !S_ISDIR(st.st_mode)) {
			remove(entryPath);
		}
	}
	closedir(dir);
}

static int path_exists(const char *path) {
	struct stat st;
	return stat(path, &st) == 0;
}

// Builds a dump folder name:
//	redump/datel DAT match: "<DAT game name> [<game id>]"
//	didn't match: "<internal name> [<game id>]"
//  complete fallback: "[<game id>]"
static void build_dump_dir_name(char *out, size_t outSize, const char *datName) {
	char baseName[160];
	strncpy(baseName, (datName && datName[0]) ? datName : &internalName[0], 128);
	baseName[128] = '\0';
	sanitize_dir_name(baseName);

	if (baseName[0]) {
		snprintf(out, outSize, "%s [%s]", baseName, &gameName[0]);
	} else {
		snprintf(out, outSize, "[%s]", &gameName[0]);
	}
}

static void get_incomplete_dir(char *out, size_t outSize) {
	snprintf(out, outSize, "%scleanrip/dumps/[%s] (incomplete)", &mountPath[0], &gameName[0]);
}

// Note: this isn't the final dump dir name, we rename at the end.
static void create_dump_directory() {
	if(selected_device_for_logs == TYPE_READONLY) {
		return;
	}

	sprintf(&dumpPath[0], "%sdumps", get_cleanrip_dir());
	create_dir(dumpPath);
	get_incomplete_dir(dumpPath, sizeof(dumpPath));
	create_dir(dumpPath);
	empty_dir(dumpPath);
	strcat(dumpPath, "/");
}

// Asks the user what to do when the final dump dir already exists
static int prompt_dump_clash(const char *existing, const char *keepBothName) {
	int overwrite = 0;
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		int xlen = (vmode->fbWidth - 38) - 30;
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(190, "This dump already exists:");
		WriteFontStyled(320, 215, existing, GetTextScaleToFitInWidth(existing, xlen), true, defaultColor);
		WriteCentre(250, "Keep both? Will save the new dump as:");
		WriteFontStyled(320, 275, keepBothName, GetTextScaleToFitInWidth(keepBothName, xlen), true, defaultColor);
		DrawSelectableButton((xlen/3), 310, -1, 340, "Overwrite", overwrite ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton((vmode->fbWidth - 38) - (xlen/3) - 40, 310, -1, 340, "Keep both", !overwrite ? B_SELECTED : B_NOSELECT, -1);
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A)));
		u32 btns = get_buttons_pressed();
		if (btns & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT))
			overwrite ^= 1;
		if (btns & PAD_BUTTON_A)
			break;
		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A)));
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	return overwrite;
}

// Renames the in-progress dump folder to its final name
static void finalize_dump_directory(const char *datName) {
	if(selected_device_for_logs == TYPE_READONLY) {
		return;
	}

	char dirName[200];
	build_dump_dir_name(dirName, sizeof(dirName), datName);

	char dumpsDir[700];
	sprintf(dumpsDir, "%sdumps/", get_cleanrip_dir());

	char srcPath[1024], dstPath[1000];
	strcpy(srcPath, dumpPath);
	srcPath[strlen(srcPath) - 1] = '\0';	// drop the trailing '/'
	snprintf(dstPath, sizeof(dstPath), "%s%s", dumpsDir, dirName);

	if (path_exists(dstPath)) {
		char timeStr[32], keepBothName[240];
		time_t curtime = time(NULL);
		strftime(timeStr, sizeof(timeStr), "%Y-%m-%d_%H-%M-%S", localtime(&curtime));
		snprintf(keepBothName, sizeof(keepBothName), "%s (%s)", dirName, timeStr);

		if (prompt_dump_clash(dirName, keepBothName)) {
			empty_dir(dstPath);
			remove(dstPath);	// assuming you didn't drop sub-dirs in there for some reason.
		} else {
			snprintf(dstPath, sizeof(dstPath), "%s%s", dumpsDir, keepBothName);
		}
	}

	if (rename(srcPath, dstPath) == 0) {
		snprintf(dumpPath, sizeof(dumpPath), "%s/", dstPath);
	} else {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(230, "Failed to rename dump folder, it was left at:");
		WriteFontStyled(320, 255, srcPath, GetTextScaleToFitInWidth(srcPath, vmode->fbWidth - 68), true, defaultColor);
		wait_press_A("to continue");
	}
}

void open_next_chunk(FILE **fp, int chunk) {
	fclose(*fp);
	*fp = NULL;
	sprintf(txtbuffer, "%s%s.part%i.iso", &dumpPath[0], &gameName[0], chunk);
	remove(&txtbuffer[0]);
	*fp = fopen(&txtbuffer[0], "wb");
	if (*fp == NULL) {
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(230, "Failed to create file:");
		WriteCentre(255, txtbuffer);
		WriteCentre(315, "Exiting in 5 seconds");
		DrawFrameFinish();
		sleep(5);
		exit(0);
	}
}

void dump_bca() {
	sprintf(txtbuffer, "%s%s.bca", &dumpPath[0], &gameName[0]);
	remove(&txtbuffer[0]);
	FILE *fp = fopen(txtbuffer, "wb");
	if (fp) {
		char bca_data[64] __attribute__((aligned(32)));
		DCZeroRange(bca_data, 64);
		DCFlushRange(bca_data, 64);
		dvd_read_bca(bca_data);
		fwrite(bca_data, 1, 0x40, fp);
		fclose(fp);
	}
}

void dump_info(char *md5, char *sha1, u32 crc32, int verified, u32 seconds, char* name) {
	if(selected_device_for_logs == TYPE_READONLY) {
		return;
	}
	
	char infoLine[1024];
	char timeLine[256];
	memset(infoLine, 0, 1024);
	memset(timeLine, 0, 256);
	time_t curtime;
	time(&curtime);
	strftime(timeLine, sizeof(timeLine), "%Y-%m-%d %H:%M:%S", localtime(&curtime));

	if(md5 && sha1 && crc32) {
		sprintf(infoLine, "--File Generated by CleanRip v%i.%i.%i--"
						  "\r\n\r\nFilename: %s\r\nInternal Name: %s\r\nMD5: %s\r\n"
						  "SHA-1: %s\r\nCRC32: %08X\r\nVersion: 1.0%i\r\nVerified: %s\r\nDuration: %u min. %u sec\r\nDumped at: %s.\r\n",
				V_MAJOR,V_MID,V_MINOR,&gameName[0],&internalName[0], md5, sha1, crc32, *(u8*)0x80000007,
				verified ? "Yes" : "No", seconds/60, seconds%60, timeLine);
	}
	else {
		sprintf(infoLine, "--File Generated by CleanRip v%i.%i.%i--"
						  "\r\n\r\nFilename: %s\r\nInternal Name: %s\r\n"
						  "CRC32: %08X\r\nVersion: 1.0%i\r\nVerified: %s\r\nDuration: %u min. %u sec\r\nDumped at: %s.\r\n"
						  "\r\n-- DO NOT USE THIS FOR REDUMP SUBMISSIONS, ENABLE CHECKSUM CALCULATIONS FOR THAT!",
				V_MAJOR,V_MID,V_MINOR,&gameName[0],&internalName[0], crc32, *(u8*)0x80000007,
				verified ? "Yes" : "No", seconds/60, seconds%60, timeLine);
	}

	if (name != NULL) {
		sprintf(txtbuffer, "%s%s-dumpinfo.txt", &dumpPath[0], &name[0]);
	}
	else {
		sprintf(txtbuffer, "%s%s-dumpinfo.txt", &dumpPath[0], &gameName[0]);
	}
	
	remove(&txtbuffer[0]);
	FILE *fp = fopen(txtbuffer, "wb");
	if (fp) {
		fwrite(infoLine, 1, strlen(&infoLine[0]), fp);
		fclose(fp);
	}
}

void renameFile(char* mountPath, char* befor, char* after, char* base) {
	char tempstr[2048];

	if (mountPath == NULL || befor == NULL || after == NULL || base == NULL) return;

	sprintf(txtbuffer, "%s%s%s", &mountPath[0], &befor[0], &base[0]);
	sprintf(tempstr, "%s%s%s", &mountPath[0], &after[0], &base[0]);
	remove(&tempstr[0]);
	if (rename(txtbuffer, tempstr) == 0) {
		print_gecko("Renamed: %s\r\n\t->%s\r\n", txtbuffer, tempstr);
	}
	else {
		print_gecko("Rename failed: %s\r\n", txtbuffer);
	}
}

char *getDiscTypeStr(int disc_type, bool isDualLayer) {
	if(disc_type == IS_NGC_DISC) {
#ifdef HW_DOL
		if(dvd_get_nr_mode()) {
			return "GameCube (NR)";
		}
#endif
		return "GameCube";
	}
	if(disc_type == IS_DATEL_DISC) {
		return "Datel";
	}
	if(disc_type == IS_WII_DISC) {
		return isDualLayer ? "Wii (dual layer)" : "Wii";
	}
	return "Unknown";
}

#define MSG_COUNT 8
#define THREAD_PRIO 128

int dump_game(int disc_type, int fs, u32 endLBA) {

	isDumping = 1;
	md5_state_t state;
	md5_byte_t digest[16];
	SHA1Context sha;
	u32 crc32 = 0;
	u32 crc100000 = 0;
	char *buffer;
	mqbox_t msgq, blockq;
	lwp_t writer;
	writer_msg *wmsg;
	writer_msg msg;
	int i;

	MQ_Init(&blockq, MSG_COUNT);
	MQ_Init(&msgq, MSG_COUNT);

	// since libogc is too shitty to be able to get the current thread priority, just force it to a known value
	LWP_SetThreadPriority(0, THREAD_PRIO);
	// writer thread should have same priority so it can be yielded to
	LWP_CreateThread(&writer, writer_thread, (void*)msgq, NULL, 0, THREAD_PRIO);

	// The read size
	u32 opt_read_size = READ_SIZE;
#ifdef HW_DOL
	if (dvd_get_nr_mode() && dvd_get_nr_verify()) {
		opt_read_size = NR_VERIFY_READ_SIZE;
	}
#endif

	u32 startLBA = 0;

	// Work out the chunk size
	u32 chunk_size_wii = options_map[WII_CHUNK_SIZE];
	u32 opt_chunk_size;
	if (chunk_size_wii == CHUNK_MAX) {
		// use 4GB chunks max for FAT drives
		if (selected_device != TYPE_READONLY && fs == TYPE_FAT) {
			long file_size_bits = pathconf("fat:/", _PC_FILESIZEBITS);
			if (file_size_bits <= 33) {
			opt_chunk_size = 4 * ONE_GIGABYTE - (opt_read_size>>11) - 1;
		} else {
			opt_chunk_size = endLBA + (opt_read_size>>11);
		}
	} else {
			opt_chunk_size = endLBA + (opt_read_size>>11);
		}
	} else {
		opt_chunk_size = (chunk_size_wii + 1) * ONE_GIGABYTE;
	}

	if (disc_type == IS_NGC_DISC || disc_type == IS_DATEL_DISC || options_map[WII_DUAL_LAYER] == SINGLE_MINI) {
		opt_chunk_size = NGC_DISC_SIZE;
	}

	create_dump_directory();

	// Dump the BCA for Nintendo discs
	if(selected_device_for_logs != TYPE_READONLY
#ifdef HW_DOL
		&& !dvd_get_nr_mode()	// NR discs have no BCA
		&& dvd_known_drive()
#endif
		) {
		dump_bca();
	}

	// Create the read buffers
	buffer = memalign(32, MSG_COUNT*(opt_read_size+sizeof(writer_msg)));
	for (i=0; i < MSG_COUNT; i++) {
		MQ_Send(blockq, (mqmsg_t)(buffer+i*(opt_read_size+sizeof(writer_msg))), MQ_MSG_BLOCK);
	}

	// Reset MD5/SHA-1/CRC
	md5_init(&state);
	SHA1Reset(&sha);
	crc32 = 0;

	// There will be chunks, name accordingly
	FILE *fp = NULL;
	if(selected_device != TYPE_READONLY) {
		if (opt_chunk_size < endLBA) {
			sprintf(txtbuffer, "%s%s.part0.iso", &dumpPath[0], &gameName[0]);
		} else {
			sprintf(txtbuffer, "%s%s.iso", &dumpPath[0], &gameName[0]);
		}
		remove(&txtbuffer[0]);
		fp = fopen(&txtbuffer[0], "wb");
		if (fp == NULL) {
			DrawFrameStart();
			DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
			WriteCentre(230, "Failed to create file:");
			WriteCentre(255, txtbuffer);
			WriteCentre(315, "Exiting in 5 seconds");
			DrawFrameFinish();
			sleep(5);
			exit(0);
		}
		msg.command = MSG_SETFILE;
		msg.data = fp;
		MQ_Send(msgq, (mqmsg_t)&msg, MQ_MSG_BLOCK);
	}

	int ret = 0;
	u32 lastLBA = 0;
	u64 lastCheckedTime = gettime();
	u64 startTime = gettime();
	int chunk = 1;
	int isKnownDatel = 0;
	char *discTypeStr = getDiscTypeStr(disc_type, endLBA == WII_D9_SIZE);

	while (!ret && (startLBA < endLBA)) {
		MQ_Receive(blockq, (mqmsg_t*)&wmsg, MQ_MSG_BLOCK);
		if(selected_device != TYPE_READONLY) {
			if (wmsg==NULL) { // asynchronous write error
				LWP_JoinThread(writer, NULL);
				fclose(fp);
				DrawFrameStart();
				DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
				WriteCentre(255, "Write Error!");
				WriteCentre(315, "Exiting in 10 seconds");
				DrawFrameFinish();
				sleep(10);
				exit(1);
			}

			if (startLBA > (opt_chunk_size * chunk)) {
				// wait for writing to finish
				vu32 sema = 0;
				msg.command = MSG_FLUSH;
				msg.data = (void*)&sema;
				MQ_Send(msgq, (mqmsg_t)&msg, MQ_MSG_BLOCK);
				while (!sema)
					LWP_YieldThread();

				// open new file
				open_next_chunk(&fp, chunk);

				// set writing file
				msg.command = MSG_SETFILE;
				msg.data = fp;
				MQ_Send(msgq, (mqmsg_t)&msg, MQ_MSG_BLOCK);
				chunk++;
			}	
		}

		opt_read_size = (startLBA + (opt_read_size>>11)) <= endLBA ? opt_read_size : ((u32)((endLBA-startLBA)<<11));

		wmsg->command =  MSG_WRITE;
		wmsg->data = wmsg+1;
		wmsg->length = opt_read_size;
		wmsg->ret_box = blockq;

		// Read from Disc
		if (disc_type == IS_DATEL_DISC) {
			ret = DVD_LowRead64Datel(wmsg->data, (u32)opt_read_size, (u64)startLBA << 11, isKnownDatel);
			if(ignoreReadErrors)
				ret = 0;
		}
		else
			ret = DVD_LowRead64(wmsg->data, (u32)opt_read_size, (u64)startLBA << 11);
		
		usleep(50);
		MQ_Send(msgq, (mqmsg_t)wmsg, MQ_MSG_BLOCK);
		if(calcChecksums) {
			// Calculate MD5
			md5_append(&state, (const md5_byte_t *) (wmsg+1), (u32) opt_read_size);
			// Calculate SHA-1
			SHA1Input(&sha, (const unsigned char *) (wmsg+1), (u32) opt_read_size);
		}
		// Always calculate CRC32
		crc32 = Crc32_ComputeBuf( crc32, wmsg+1, (u32) opt_read_size);

		if(disc_type == IS_DATEL_DISC && (((u64)startLBA<<11) + opt_read_size == 0x100000)){
			crc100000 = crc32;
			isKnownDatel = datel_findCrcSum(crc100000);
			DrawFrameStart();
			DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
			if(!isKnownDatel) {
				WriteCentre(215, "(Warning: This disc will take a while to dump!)");
			}
			sprintf(txtbuffer, "%s CRC100000=%08X", (isKnownDatel ? "Known":"Unknown"), crc100000);
			WriteCentre(255, txtbuffer);
			u64 waitTimeStart = gettime();
			wait_press_A_exit_B(false);
			startTime += (gettime() - waitTimeStart);	// Don't throw time off because we'd paused here
		}

		check_exit_status();
	
		u32 pressedButtons = get_buttons_pressed();

		if (pressedButtons & PAD_BUTTON_B) {
			ret = -61;
		}
		if (pressedButtons & PAD_BUTTON_Y) {
			newProgressDisplay ^= 1;
		}
		// Update status every second
		u64 curTime = gettime();
		s32 timePassed = diff_msec(lastCheckedTime, curTime);
		if (timePassed >= 1000) {
			u32 bytes_since_last_read = (u32)(((startLBA - lastLBA)<<11) * (1000.0f/timePassed));
			u64 remainder = (((u64)endLBA - startLBA)<<11) - opt_read_size;
			u32 etaTime = (remainder / bytes_since_last_read);
			DrawFrameStart();
			if(newProgressDisplay) {
				sprintf(txtbuffer, "Rate: %4.2fKB/s\nETA: %02d:%02d:%02d",
					(float)bytes_since_last_read/1024.0f,
					(int)((etaTime/3600)%60),(int)((etaTime/60)%60),(int)(etaTime%60));
					
					DrawProgressDetailed((int)((float)((float)startLBA/(float)endLBA)*100), txtbuffer, 
						(int) (((u64) ((u64) startLBA << 11)) / (1024*1024)),
						(int) (((u64) ((u64) endLBA << 11)) / (1024*1024)), discTypeStr, calcChecksums, disc_type, -1);
			}
			else {
				sprintf(txtbuffer, "%dMB %4.2fKB/s - ETA %02d:%02d:%02d",
					(int) (((u64) ((u64) startLBA << 11)) / (1024*1024)),
					(float)bytes_since_last_read/1024.0f,
					(int)((etaTime/3600)%60),(int)((etaTime/60)%60),(int)(etaTime%60));
				DrawProgressBar((int)((float)((float)startLBA/(float)endLBA)*100), txtbuffer, disc_type);
			}
      		DrawFrameFinish();
  			lastCheckedTime = curTime;
			lastLBA = startLBA;
		}
		startLBA+=opt_read_size>>11;
	}
	if(calcChecksums) {
		md5_finish(&state, digest);
	}

	// signal writer to finish
	MQ_Send(msgq, (mqmsg_t)NULL, MQ_MSG_BLOCK);
	LWP_JoinThread(writer, NULL);
	if(selected_device != TYPE_READONLY) {
		fclose(fp);
	}

	free(buffer);
	MQ_Close(blockq);
	MQ_Close(msgq);

	if(ret != -61 && ret) {
		// startLBA is where the failed read started
		int errorMb = (int) (((u64) ((u64) startLBA << 11)) / (1024*1024));
		DrawFrameStart();
		if(newProgressDisplay) {
			// Keep the progress screen up, mark the error on the disc
			int percent = (int)((float)((float)startLBA/(float)endLBA)*100);
			sprintf(txtbuffer, "Read error at %dMB\n%s", errorMb, dvd_error_str());
			print_gecko("Error at %dMB: %s\r\n",errorMb,dvd_error_str());
			DrawProgressDetailed(percent, txtbuffer, errorMb,
							(int) (((u64) ((u64) endLBA << 11)) / (1024*1024)), discTypeStr, calcChecksums, disc_type, percent);
			dvd_motor_off(1);
			DrawFrameFinish();
			while ((get_buttons_pressed() & PAD_BUTTON_A));
			while (!(get_buttons_pressed() & PAD_BUTTON_A));
		}
		else {
			DrawEmptyBox (30,180, vmode->fbWidth-38, 350, COLOR_BLACK);
			sprintf(txtbuffer, "%s",dvd_error_str());
			print_gecko("Error at %dMB: %s\r\n",errorMb,txtbuffer);
			WriteCentre(255,txtbuffer);
			dvd_motor_off(1);
			wait_press_A("to continue");
		}
		return 0;
	}
	else if (ret == -61) {
		DrawFrameStart();
		DrawEmptyBox (30,180, vmode->fbWidth-38, 350, COLOR_BLACK);
		sprintf(txtbuffer, "Copy Cancelled");
		print_gecko("%s\r\n",txtbuffer);
		WriteCentre(255,txtbuffer);
		dvd_motor_off(0);
		wait_press_A("to continue");
		return 0;
	}
	else {
		u32 copyMins = diff_sec(startTime, gettime())/60;
		int verified = 0;
		char tempstr[32];

		if ((disc_type == IS_DATEL_DISC)) {
				dump_skips(&dumpPath[0], crc100000);
		}
		char md5sum[64];
		char sha1sum[64];
		memset(&md5sum[0], 0, 64);
		memset(&sha1sum[0], 0, 64);
		if (calcChecksums) {
			int i; for (i=0; i<16; i++) sprintf(&md5sum[i*2],"%02x",digest[i]);
			if(SHA1Result(&sha)) {
				for (i=0; i<5; i++) sprintf(&sha1sum[i*8],"%08x",sha.Message_Digest[i]);
			}
			else {
				sprintf(sha1sum, "Error computing SHA-1");
			}
		}
		char* name = NULL;
		int availableVerificationType = verify_is_available(disc_type);
		if(availableVerificationType != VERIFY_INTERNAL_CRC && calcChecksums) {
			verified = verify_findMD5Sum(&md5sum[0], disc_type);
		}
		else {
			verified = verify_findCrc32(crc32, disc_type);
		}
		if (verified && availableVerificationType != VERIFY_INTERNAL_CRC) {
			if (opt_chunk_size < endLBA) {
				for (int i = 0; i < chunk; i++) {
					sprintf(tempstr, ".part%i.iso", i);
					renameFile(&dumpPath[0], &gameName[0], verify_get_name(0), &tempstr[0]);
				}
			}
			else {
				renameFile(&dumpPath[0], &gameName[0], verify_get_name(0), ".iso");
			}
			renameFile(&dumpPath[0], &gameName[0], verify_get_name(0), ".bca");

			name = verify_get_name(0);
		}
		if ((disc_type == IS_DATEL_DISC)) {
			verified = datel_findMD5Sum(&md5sum[0]);
			if (verified) {
				renameFile(&dumpPath[0], &gameName[0], datel_get_name(0), ".iso");
				renameFile(&dumpPath[0], &gameName[0], datel_get_name(0), ".skp");
				renameFile(&dumpPath[0], &gameName[0], datel_get_name(0), ".bca");

				name = datel_get_name(0);
			}
		}
		char datName[256];
		snprintf(datName, sizeof(datName), "%s", name ? name : "");
		if(calcChecksums) {
			dump_info(&md5sum[0], &sha1sum[0], crc32, verified, diff_sec(startTime, gettime()), name);
			print_gecko("MD5: %s\r\n", verified ? "Verified OK" : "Not Verified ");

		}
		if(!calcChecksums) {
			dump_info(NULL, NULL, crc32, verified, diff_sec(startTime, gettime()), NULL);
		}
		if ((disc_type == IS_DATEL_DISC) && !(verified)) {
			dump_skips(&dumpPath[0], crc100000);
			
			char tempstr[32];
			sprintf(tempstr, "datel_%08x", crc100000);
			renameFile(&dumpPath[0], &gameName[0], &tempstr[0], ".iso");
			renameFile(&dumpPath[0], &gameName[0], &tempstr[0], "-dumpinfo.txt");
			renameFile(&dumpPath[0], &gameName[0], &tempstr[0], ".skp");
			renameFile(&dumpPath[0], &gameName[0], &tempstr[0], ".bca");
		}
		// All files are written, rename the folder to its final name
		finalize_dump_directory(datName);

		DrawFrameStart();
		DrawProgressDetailed((int)((float)((float)startLBA/(float)endLBA)*100), "Finished", 
						(int) (((u64) ((u64) startLBA << 11)) / (1024*1024)),
						(int) (((u64) ((u64) endLBA << 11)) / (1024*1024)), discTypeStr, calcChecksums, disc_type, -1);
		DrawEmptyBox (30,180, vmode->fbWidth-38, 350, COLOR_BLACK);
		sprintf(txtbuffer,"Copy completed in %u mins. Press A",copyMins);
		WriteCentre(190,txtbuffer);
		sprintf(txtbuffer, "%s: %s", (availableVerificationType != VERIFY_INTERNAL_CRC) ? "MD5" : "CRC32", verified ? "Verified OK" : "");
		WriteCentre(230, txtbuffer);
		if ((disc_type == IS_DATEL_DISC)) {
			WriteCentre(255, verified ? datel_get_name(1) : "Not Verified with datel.dat");
		}
		else {
			if(verified) {
				WriteCentre(255, (availableVerificationType != VERIFY_INTERNAL_CRC) ? verify_get_name(1) : "Verified disc dump");
			}
			else {
				WriteCentre(255, "Not verified with redump DAT");
			}
		}
		WriteCentre(280, &md5sum[0]);
		dvd_motor_off(1);
		wait_press_A_exit_B(false);
	}
	return 1;
}

static u32 get_disc_end_lba(int disc_type) {
	if (disc_type == IS_NGC_DISC || disc_type == IS_DATEL_DISC) {
		return NGC_DISC_SIZE;
	}
	switch (options_map[WII_DUAL_LAYER]) {
		case AUTO_DETECT:	return detect_duallayer_disc();
		case SINGLE_MINI:	return WII_D1_SIZE;
		case DUAL_LAYER:	return WII_D9_SIZE;
		default:			return WII_D5_SIZE;
	}
}

static u64 dir_files_size(const char *path) {
	u64 total = 0;
	DIR *dir = opendir(path);
	if (!dir) {
		return 0;
	}
	char entryPath[1280];
	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) {
			continue;
		}
		snprintf(entryPath, sizeof(entryPath), "%s/%s", path, ent->d_name);
		struct stat st;
		if (stat(entryPath, &st) == 0 && !S_ISDIR(st.st_mode)) {
			total += st.st_size;
		}
	}
	closedir(dir);
	return total;
}

// Checks the dump device has room for the whole disc
static int check_free_space(u32 endLBA) {
	if (selected_device == TYPE_READONLY) {
		return 1;
	}

	struct statvfs sv;
	if (statvfs(&mountPath[0], &sv) != 0) {
		print_gecko("statvfs failed on %s, skipping free space check\r\n", &mountPath[0]);
		return 1;
	}
	u64 blockSize = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
	u64 freeBytes = (u64)sv.f_bavail * blockSize;
	// Leftovers from an earlier aborted dump of this disc get deleted first
	char incompleteDir[1024];
	get_incomplete_dir(incompleteDir, sizeof(incompleteDir));
	freeBytes += dir_files_size(incompleteDir);
	// ISO plus a little room for the BCA, info file, the dir, etc
	u64 neededBytes = ((u64)endLBA << 11) + (256*1024);
	print_gecko("Free space: %llu bytes, needed: %llu bytes\r\n", freeBytes, neededBytes);
	if (freeBytes >= neededBytes) {
		return 1;
	}

	char line[64];
	sprintf(line, "Need %u MB, %u MB available",
		(u32)((neededBytes + 1024*1024 - 1) / (1024*1024)), (u32)(freeBytes / (1024*1024)));
	int goBack = 1;
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	while (1) {
		DrawFrameStart();
		int xlen = (vmode->fbWidth - 38) - 30;
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		WriteCentre(205, "Not enough free space on the device");
		WriteCentre(230, line);
		WriteCentre(255, "Return to device selection or exit?");
		DrawSelectableButton((xlen/3), 310, -1, 340, "Return", goBack ? B_SELECTED : B_NOSELECT, -1);
		DrawSelectableButton((vmode->fbWidth - 38) - (xlen/3), 310, -1, 340, "Exit", !goBack ? B_SELECTED : B_NOSELECT, -1);
		DrawFrameFinish();
		while (!(get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A)));
		u32 btns = get_buttons_pressed();
		if (btns & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT))
			goBack ^= 1;
		if (btns & PAD_BUTTON_A)
			break;
		while ((get_buttons_pressed() & (PAD_BUTTON_RIGHT | PAD_BUTTON_LEFT | PAD_BUTTON_A)));
	}
	while ((get_buttons_pressed() & PAD_BUTTON_A));
	if (!goBack) {
		print_gecko("Exit\r\n");
		exit(0);
	}
	return 0;
}

static void unmount_device(int fs) {
	int device = selected_device_for_logs;
	if (device == TYPE_READONLY) {
		return;
	}
	if (fs == TYPE_FAT) {
		fatUnmount("fat:/");
	}
	else if (fs == TYPE_NTFS) {
		ntfsUnmount(mounts[0].name, true);
		free(mounts);
		mounts = NULL;
	}
	if (device == TYPE_SD) {
		sdcard->shutdown(sdcard);
	}
#ifdef HW_DOL
	else if (device == TYPE_M2LOADER) {
		m2loader->shutdown(m2loader);
	}
#else
	else if (device == TYPE_USB) {
		usb->shutdown(usb);
	}
#endif
}

int main(int argc, char **argv) {
#ifdef HW_RVL
	// disable ahbprot and reload IOS to clear up memory
	IOS_ReloadIOS(IOS_GetVersion());
	disable_ahbprot();
#endif
	Initialise();
#ifdef HW_RVL
	iosversion = IOS_GetVersion();
#endif
	if(usb_isgeckoalive(1)) {
		usb_flush(1);
		print_usb = 1;
	}
	print_gecko("CleanRip Version %i.%i.%i\r\n",V_MAJOR, V_MID, V_MINOR);
	print_gecko("Arena Size: %iKb\r\n",(SYS_GetArena1Hi()-SYS_GetArena1Lo())/1024);

#ifdef HW_RVL
	print_gecko("Running on IOS ver: %i\r\n", iosversion);
#endif
	show_disclaimer();
#ifdef HW_RVL
	hardware_checks();
#endif

	// Ask the user if they want checksum calculations enabled this time?
	calcChecksums = DrawYesNoDialog("Enable checksum calculations?",
									"(Enabling will add about 3 minutes)");

	int reuseSettings = NOT_ASKED;
	int forceDeviceSelect = 0;
	int fs = 0;
	while (1) {
		int ret = 0;
		if(reuseSettings == NOT_ASKED || reuseSettings == ANSWER_NO || forceDeviceSelect) {
			forceDeviceSelect = 0;
			select_device_type(&selected_device, false);
			if (selected_device != TYPE_READONLY) {
				fs = filesystem_type();
				ret = -1;
				do {
					ret = initialise_device(fs, &selected_device);
					selected_device_for_logs = selected_device;
				} while (ret != 1);
			}
			else {
				// Ask if logs should be dumped and to where.
				select_device_type(&selected_device_for_logs, true);
				if (selected_device_for_logs != TYPE_READONLY) {
					fs = filesystem_type();
					ret = -1;
					do {
						ret = initialise_device(fs, &selected_device_for_logs);
					} while (ret != 1);
				}
			}
		}

		if(selected_device_for_logs != TYPE_READONLY && calcChecksums) {
			// Try to load up redump.org dat files
			verify_init(get_cleanrip_dir());
#ifdef HW_RVL
			// Ask the user if they want to download new ones
			verify_download(get_cleanrip_dir());

			// User might've got some new files.
			verify_init(get_cleanrip_dir());
#endif
		}

		// Init the drive and try to detect disc type
		ret = NO_DISC;
		do {
			ret = initialise_dvd();
		} while (ret == NO_DISC);

		int disc_type = identify_disc();

		if (disc_type == IS_UNK_DISC) {
			disc_type = force_disc();
		}

		if(reuseSettings == NOT_ASKED || reuseSettings == ANSWER_NO) {
			if (disc_type == IS_WII_DISC && selected_device != TYPE_READONLY) {
				get_settings(disc_type);
			}
		
			// Ask the user if they want to force Datel check this time?
			if(selected_device != TYPE_READONLY && DrawYesNoDialog("Is this a unlicensed datel disc?",
								 "(Will attempt auto-detect if no)")) {
				disc_type = IS_DATEL_DISC;
				datel_init(get_cleanrip_dir());
#ifdef HW_RVL
				datel_download(get_cleanrip_dir());
				datel_init(get_cleanrip_dir());
#endif
				calcChecksums = 1;
			}
			if ((disc_type == IS_DATEL_DISC) && DrawYesNoDialog("Ignore disc read errors?",
				"(Recommended for Wii Freeloader)")) {
				ignoreReadErrors = 1;
			}
			else ignoreReadErrors = 0;
		}
		
		if(reuseSettings == NOT_ASKED) {
			if(DrawYesNoDialog("Remember settings?",
								 "Will only ask again next session")) {
				reuseSettings = ANSWER_YES;
			}
		}

		// Make sure the whole disc fits on the selected device before starting
		u32 endLBA = get_disc_end_lba(disc_type);
		if (!check_free_space(endLBA)) {
			unmount_device(fs);
			forceDeviceSelect = 1;
			continue;
		}

		verify_type_in_use = verify_is_available(disc_type);
		ret = dump_game(disc_type, fs, endLBA);
		isDumping = 0;
		verify_type_in_use = 0;
		dumpCounter += (ret ? 1 : 0);
		
		DrawFrameStart();
		DrawEmptyBox(30, 180, vmode->fbWidth - 38, 350, COLOR_BLACK);
		sprintf(txtbuffer, "%i disc(s) dumped", dumpCounter);
		WriteCentre(190, txtbuffer);
		WriteCentre(255, "Dump another disc?");
		wait_press_A_exit_B(false);
	}

	return 0;
}
