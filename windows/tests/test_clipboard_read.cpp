#include "Transfer.h"
#include "FileCopyIntent.h"
#include <cstdio>
#include <shellapi.h>
#include "WinFs.h"
// 手动运行，仅检查文件清单生成阶段，不打印路径，不改写剪贴板。
int main() {
    if (!IsClipboardFormatAvailable(CF_HDROP)) return 2;
    if (!OpenClipboard(nullptr)) return 3;
    auto drop=static_cast<HDROP>(GetClipboardData(CF_HDROP));
    wchar_t first[1025]{};
    auto len=drop?DragQueryFileW(drop,0,first,1025):0;
    CloseClipboard();
    if(!len || len>=1024) return 4;
    auto folder=tv::fs::parentPath(first);
    if(folder.empty()) return 5;
    tv::Transfer transfer(folder);
    auto seq=GetClipboardSequenceNumber();
    auto stale=transfer.copiedFiles(seq-1);
    if(stale) return 8;
    tv::FileCopyIntent intent;
    intent.begin(seq,GetTickCount64());
    transfer.prepareCopy(intent);
    if(intent.take(GetTickCount64())) return 6;
    // 仅在手动测试进程内模拟上一次的序号，不写入系统剪贴板。
    intent.begin(seq-1,GetTickCount64());
    transfer.prepareCopy(intent);
    auto data=intent.take(GetTickCount64());
    if(intent.take(GetTickCount64())) return 7;
    puts(!data ? "pending" : data->find("error")!=std::string::npos ? "path validation" :
        data->find("name")!=std::string::npos ? "manifest" : "no files");
    return !data || data->find("name")==std::string::npos;
}
