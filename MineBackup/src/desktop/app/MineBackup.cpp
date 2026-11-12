#include "Application.h"
#include "text_to_text.h"

#include <string>
#include <vector>

#ifdef _WIN32
#include "DesktopPlatform.h"
#include <shellapi.h>

int WINAPI WinMain(
	_In_ HINSTANCE instance,
	_In_opt_ HINSTANCE,
	_In_ LPSTR,
	_In_ int showCommand) {
	const HRESULT comStatus = CoInitializeEx(nullptr,
		COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (FAILED(comStatus)) {
		const std::wstring message = L"Could not initialize the Windows file-dialog service (HRESULT "
			+ std::to_wstring(static_cast<unsigned long>(comStatus)) + L").";
		MessageBoxW(nullptr, message.c_str(), L"MineBackup", MB_OK | MB_ICONERROR);
		return 1;
	}
	struct ComLifetime { ~ComLifetime() { CoUninitialize(); } } comLifetime;
	int argumentCount = 0;
	wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
	ApplicationEntryContext context;
	if (arguments) {
		context.arguments.assign(arguments, arguments + argumentCount);
		LocalFree(arguments);
	}
	context.nativeInstance = reinterpret_cast<void*>(instance);
	context.showCommand = showCommand;
	return RunApplication(context);
}
#else
int main(int argc, char** argv) {
	ApplicationEntryContext context;
	context.arguments.reserve(static_cast<std::size_t>(argc));
	context.arguments.push_back(L"MineBackup");
	for (int index = 1; index < argc; ++index) {
		if (argv[index]) context.arguments.push_back(utf8_to_wstring(argv[index]));
	}
	return RunApplication(context);
}
#endif
