#pragma once
#include "Gmapi.h"
#include "GameMakerMath.h"
#include "d3d_adapter.h"
#include <variant>
#include <string>

typedef double GMReal;
typedef const char* GMString;

#define expReal extern "C" __declspec(dllexport) GMReal _cdecl
#define expString extern "C" __declspec(dllexport) GMString _cdecl

#define fnReal GMReal _cdecl
#define fnString GMString _cdecl

#define finish return 1.0
#define fail return 0.0
#define reterror return gm::noone

constexpr GMReal ds_type_map = 0;
constexpr GMReal ds_type_list = 1;
constexpr GMReal ds_type_stack = 2;
constexpr GMReal ds_type_grid = 3;
constexpr GMReal ds_type_queue = 4;
constexpr GMReal ds_type_priority = 5;

gm::CGMVariable GetResource(GMString res);
gm::CGMVariable GetResource(std::string res);
GMString ChangeCoding(GMString str, GMString inputCoding, GMString outputCoding);
GMString string_to_cstr(const std::string& str);
GMString STRCPY(GMString str);
void D3DCheck(HRESULT result, int pos);

extern bool show_error;
extern HWND GMWindowsHandle;
extern gm::CGMAPI* gmapi;
extern GMReal PropertyMap, NameMap;
extern void* Device;   // D3D8/9 设备对象, 不透明指针, 只经 d3d:: 适配器使用

extern std::string GMReturnString;

typedef std::variant<std::string, GMReal> dynamic;

void ShowMessage(std::string&& str, std::string&& caption, UINT type);

#define simplecatch(funcname, returns)													\
	catch (const std::exception& e)														\
	{																					\
		if (show_error)																	\
		{																				\
			ShowMessage("在执行函数 " funcname " 出现错误：\n" + std::string(e.what()),	\
				"NatureEnhance Error", MB_OK | MB_ICONERROR);							\
		}																				\
		return returns;																	\
	}

#define msb_none 0
#define msb_error 1
#define msb_warning 2

void DEBUG(std::string str);
void console_write(const std::string& info, int mode = msb_none);

expReal BufferToTexture(GMReal buffer, GMReal gmtex, GMReal w, GMReal h);
expReal TimerGet();
expReal DefaultArray(GMString name, GMString expr, GMReal force);
expString DefaultArrayProbe(GMString expr);
expReal VarCopy(GMString nameDst, GMString nameSrc);
expReal ArrayLocalResize(GMString name, GMReal rows, GMReal cols);
expReal ArrayLocalResizeRow(GMString name, GMReal row, GMReal cols);
expReal ArrayGlobalResize(GMString name, GMReal rows, GMReal cols);
expReal ArrayGlobalResizeRow(GMString name, GMReal row, GMReal cols);
void StringReplaceAll(std::string & str, const std::string& from, const std::string& to);

void instance_set_scale(int id, GMReal xscale, GMReal yscale);

// 致命错误遗书：传入文件路径启用，空串关闭。
expReal MCPFatalInit(GMString reportPath);