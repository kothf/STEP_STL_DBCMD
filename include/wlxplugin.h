#ifndef _WLXPLUGIN_H
#define _WLXPLUGIN_H

#include "common.h"

#define lc_copy             1
#define lc_newparams        2
#define lc_selectall        3
#define lc_setpercent       4

#define lcp_wraptext        1
#define lcp_fittowindow     2
#define lcp_ansi            4
#define lcp_ascii           8
#define lcp_variable        12
#define lcp_forceshow       16
#define lcp_fitlargeronly   32
#define lcp_center          64
#define lcp_darkmode        128
#define lcp_darkmodenative  256

#define LISTPLUGIN_OK       0
#define LISTPLUGIN_ERROR    1

typedef struct {
    int size;
    DWORD PluginInterfaceVersionLow;
    DWORD PluginInterfaceVersionHi;
    char DefaultIniName[MAX_PATH];
} ListDefaultParamStruct;

#ifdef __cplusplus
extern "C" {
#endif

WLX_EXPORT HWND DCPCALL ListLoad(HWND ParentWin, char* FileToLoad, int ShowFlags);
WLX_EXPORT int  DCPCALL ListLoadNext(HWND ParentWin, HWND PluginWin, char* FileToLoad, int ShowFlags);
WLX_EXPORT void DCPCALL ListCloseWindow(HWND ListWin);
WLX_EXPORT void DCPCALL ListGetDetectString(char* DetectString, int maxlen);
WLX_EXPORT int  DCPCALL ListSendCommand(HWND ListWin, int Command, int Parameter);
WLX_EXPORT void DCPCALL ListSetDefaultParams(ListDefaultParamStruct* dps);

#ifdef __cplusplus
}
#endif

#endif /* _WLXPLUGIN_H */
