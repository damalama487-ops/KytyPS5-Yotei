#pragma once
#include "directMiss.h"
#include <cstdlib>
#include <initializer_list>
#include <ctime>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwchar>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace YoteiDirectMiss {
static bool showWarning() {
	if (auto p=std::getenv("KYTY_DIRECT_MISS_UI"); p && (*p=='0'||*p=='1')) return *p=='1';
	for (const char* name: {"KYTY_R3_OUT_DIR","KYTY_TEST_PAD_SCRIPT","KYTY_TEST_GAMEPLAY_DRAWS","KYTY_R3_FRAME"})
		if (auto p=std::getenv(name); p && *p && !(p[0]=='0' && !p[1])) return false;
	return true;
}
#ifdef _WIN32
static wchar_t message[1536];
static DWORD WINAPI notifyPlayer(void*) {
	MessageBoxW(nullptr,message,L"Yotei — Direct Auto",MB_OK|MB_ICONWARNING|MB_SETFOREGROUND);
	return 0;
}
#endif
inline void Output::open() {
#ifdef _WIN32
	CreateDirectoryW(L"_Logs",nullptr);
	const auto pid=GetCurrentProcessId();
#else
	::mkdir("_Logs",0700);
	const auto pid=getpid();
#endif
	std::snprintf(name,sizeof(name),"_Logs/DirectAutoMiss-%llu-%lu.log",U(std::time(nullptr)),(unsigned long)pid);
	file=std::fopen(name,"wbx");
	ok=file!=nullptr;
	detail("%s","DIRECT_AUTO_DETAIL version=1 create_fields=request_address,request_bytes,joined,score copy_fields=bytes,low,high,count candidate_fields=hot,gpu,extra1,extra2\n");
}
inline void Output::finish(U frame,U tick,U i,const Side& s,unsigned mode,unsigned slots,U used) {
	char summary[512];
	std::snprintf(summary,sizeof(summary),
		"DIRECT_AUTO_MISS version=1 frame=%llu gc=%llu addr=0x%llx peer=0x%llx reason=%s first_gc=%llu last_gc=%llu copy_ticks=%llu bytes=%llu mode=%u slots=%u used=%llu",
		frame,tick,base[i],base[1-i],s.reason,s.first,s.last,s.ticks,s.bytes,mode,slots,used);
	if (file) {
		if (std::fprintf(file,"%s\n",summary)<0) ok=false;
		if (std::fclose(file)!=0) ok=false;
	}
	const bool ui=showWarning();
	std::fprintf(stderr,"%s report=%s ui=%u action=save_log_and_restart\n",summary,ok?name:"stderr_only",unsigned(ui));
	std::fflush(stderr);
#ifdef _WIN32
	if (!ui) return;
	wchar_t path[1024]{};
	std::mbstowcs(path,name,1023);
	wchar_t full[1024]{};
	const DWORD n=GetFullPathNameW(path,1024,full,nullptr);
	std::swprintf(message,1536,
		L"Один из буферов не перешёл на прямой доступ. Возможна потеря FPS.\n\n"
		L"Сохраните игру, отправьте разработчику %ls и перезапустите игру.\n%ls",
		ok?L"этот файл":L"журнал запуска (отдельный файл записать не удалось)",ok?(n && n<1024?full:path):L"");
	if (HANDLE h=CreateThread(nullptr,0,notifyPlayer,nullptr,0,nullptr)) CloseHandle(h);
	else { std::fprintf(stderr,"DIRECT_AUTO_DETAIL ui_error=%lu\n",GetLastError()); std::fflush(stderr); }
#endif
}
} // namespace YoteiDirectMiss
