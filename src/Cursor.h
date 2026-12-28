#pragma once

namespace FMC
{
	// Undo a Windows pointer change left behind by a crash with a menu open.
	void RestorePointerFromLastRun();
	// Call from SKSEPlugin_Load (needs the trampoline).
	void InstallHooks();
	// Call from SKSEPlugin_Load: releases a clip to the game window while another app is in front.
	void StartBackgroundUnclip();
	// Call on kPostLoad (other plugins are loaded): refuse their ClipCursor while another app is in front.
	void HookClipCursorCalls();
	// Call on kDataLoaded (game window and other plugins exist by then).
	void OnDataLoaded();
	// Request a settings reload on the input-dispatch thread after the menu writes the INI.
	void RequestSettingsReload();
}
