#include "Cursor.h"
#include "Settings.h"

#include <cstring>
#include <thread>

// Releases a cursor clip that confines the mouse to the game window while the game is NOT
// the foreground window.
//
// SSE Display Tweaks (LockCursor = true) clips the cursor to the window on WM_WINDOWPOSCHANGED
// and WM_SIZING without checking focus. While Skyrim starts in the background (the player
// switched to another app during loading), the game moves/resizes its window several times,
// and each time the mouse gets trapped inside the game window although another app is in front.
// Display Tweaks only releases the clip on WM_KILLFOCUS / WA_INACTIVE, which never arrive for a
// window that never had focus.
//
// This runs from plugin load on its own thread, long before the window is subclassed on
// kDataLoaded, and only ever acts while another window is in front, so the lock in play stays.

namespace FMC
{
	namespace
	{
		constexpr auto kPollInterval = 100ms;
		constexpr char kGameWindowClass[] = "Skyrim Special Edition";

		struct FindCtx
		{
			DWORD pid;
			HWND  found;
		};

		BOOL CALLBACK FindGameWindow(HWND a_hwnd, LPARAM a_param)
		{
			auto& ctx = *reinterpret_cast<FindCtx*>(a_param);
			DWORD pid = 0;
			::GetWindowThreadProcessId(a_hwnd, &pid);
			if (pid != ctx.pid)
				return TRUE;
			char cls[64]{};
			::GetClassNameA(a_hwnd, cls, sizeof(cls));
			if (std::string_view(cls) != kGameWindowClass)
				return TRUE;
			ctx.found = a_hwnd;
			return FALSE;
		}

		bool ForegroundIsOurs(HWND a_game)
		{
			const HWND fg = ::GetForegroundWindow();
			if (!fg)
				return true;  // desktop switch / secure desktop: leave the clip alone
			if (fg == a_game)
				return true;
			DWORD pid = 0;
			::GetWindowThreadProcessId(fg, &pid);
			return pid == ::GetCurrentProcessId();  // our own dialogs (SKSE/plugin message boxes)
		}

		bool ClipIsGameWindow(HWND a_game)
		{
			RECT clip{};
			if (!::GetClipCursor(&clip))
				return false;
			const RECT all{
				::GetSystemMetrics(SM_XVIRTUALSCREEN),
				::GetSystemMetrics(SM_YVIRTUALSCREEN),
				::GetSystemMetrics(SM_XVIRTUALSCREEN) + ::GetSystemMetrics(SM_CXVIRTUALSCREEN),
				::GetSystemMetrics(SM_YVIRTUALSCREEN) + ::GetSystemMetrics(SM_CYVIRTUALSCREEN)
			};
			if (::EqualRect(&clip, &all))
				return false;  // not clipped
			RECT win{};
			if (!::GetWindowRect(a_game, &win))
				return false;
			// Display Tweaks clips to GetWindowRect; FMC's Reclip uses the client rect. Either way
			// the clip lies inside the window rect. Anything else belongs to someone else.
			RECT inter{};
			return ::IntersectRect(&inter, &clip, &win) && ::EqualRect(&inter, &clip);
		}

		// ---- ClipCursor import hook -------------------------------------------------
		// Clipping moves the pointer into the clip rect at once, so releasing it afterwards (the
		// watcher below) still leaves the pointer jumped onto the game window. Refusing the call
		// while another app is in front avoids both the trap and the jump.

		using ClipCursor_t = BOOL(WINAPI*)(const RECT*);
		ClipCursor_t      g_origClipCursor{};
		std::atomic<std::uint32_t> g_refused{};

		bool OtherAppInFront()
		{
			const HWND fg = ::GetForegroundWindow();
			if (!fg)
				return false;
			DWORD pid = 0;
			::GetWindowThreadProcessId(fg, &pid);
			return pid != ::GetCurrentProcessId();
		}

		BOOL WINAPI ClipCursorHook(const RECT* a_rect)
		{
			if (a_rect && OtherAppInFront()) {
				const auto n = ++g_refused;
				if (n <= 20 || n % 100 == 0)
					logger::info("Refused a cursor clip while another app is in front (#{})", n);
				return TRUE;
			}
			return g_origClipCursor(a_rect);
		}

		// Rewrites a_module's import of user32!ClipCursor. Returns the number of slots patched.
		int PatchClipCursorImport(HMODULE a_module)
		{
			if (!a_module)
				return 0;
			const auto base = reinterpret_cast<std::uint8_t*>(a_module);
			const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!dir.VirtualAddress)
				return 0;
			int patched = 0;
			for (auto desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name; ++desc) {
				if (::_stricmp(reinterpret_cast<const char*>(base + desc->Name), "user32.dll") != 0 || !desc->OriginalFirstThunk)
					continue;
				auto names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
				auto slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
				for (; names->u1.AddressOfData; ++names, ++slots) {
					if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal))
						continue;
					const auto ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
					if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), "ClipCursor") != 0)
						continue;
					if (reinterpret_cast<void*>(slots->u1.Function) == reinterpret_cast<void*>(&ClipCursorHook))
						continue;
					DWORD old = 0;
					if (!::VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &old))
						continue;
					slots->u1.Function = reinterpret_cast<ULONGLONG>(&ClipCursorHook);
					::VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), old, &old);
					++patched;
				}
			}
			return patched;
		}

		// ---- fallback watcher ----------------------------------------------------------
		// Catches clips from code the import hook doesn't cover, and puts the pointer back.

		void Watch()
		{
			const DWORD pid = ::GetCurrentProcessId();
			HWND        game = nullptr;
			std::uint32_t released = 0;
			POINT lastFree{};
			bool  haveLastFree = false;
			for (;;) {
				std::this_thread::sleep_for(kPollInterval);
				if (!game || !::IsWindow(game)) {
					FindCtx ctx{ pid, nullptr };
					::EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&ctx));
					game = ctx.found;
					if (!game)
						continue;
				}
				if (ForegroundIsOurs(game)) {
					haveLastFree = false;
					continue;
				}
				if (!ClipIsGameWindow(game)) {
					haveLastFree = ::GetCursorPos(&lastFree) != 0;
					continue;
				}
				::ClipCursor(nullptr);
				if (haveLastFree)
					::SetCursorPos(lastFree.x, lastFree.y);  // undo the jump the clip caused
				++released;
				if (released <= 20 || released % 100 == 0) {
					char fgTitle[128]{};
					::GetWindowTextA(::GetForegroundWindow(), fgTitle, sizeof(fgTitle));
					logger::info("Released a cursor clip to the game window while \"{}\" is in front (#{}, pointer {})", fgTitle, released,
						haveLastFree ? "put back" : "left");
				}
			}
		}

		bool g_enabled{};
	}

	void HookClipCursorCalls()
	{
		if (!g_enabled)
			return;
		g_origClipCursor = reinterpret_cast<ClipCursor_t>(::GetProcAddress(::GetModuleHandleW(L"user32.dll"), "ClipCursor"));
		if (!g_origClipCursor) {
			logger::warn("user32!ClipCursor not found; clip hook not installed");
			return;
		}
		const int dt = PatchClipCursorImport(::GetModuleHandleW(L"SSEDisplayTweaks.dll"));
		const int game = PatchClipCursorImport(::GetModuleHandleW(nullptr));
		logger::info("ClipCursor hook: SSEDisplayTweaks.dll {} slot(s), game {} slot(s)", dt, game);
	}

	void StartBackgroundUnclip()
	{
		Settings s;
		s.Load();
		if (!s.unclipInBackground) {
			logger::info("Background unclip off (bUnclipInBackground=0)");
			return;
		}
		g_enabled = true;
		std::thread(Watch).detach();
		logger::info("Background unclip watcher started");
	}
}
