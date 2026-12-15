"""用模拟服务管理器验证安装分支，不操作本机服务和注册表。"""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[2]/'windows/host/Service.cpp').read_text('utf8')
start = source.index('    ScHandle svc{OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS)};', source.index('int installService()'))
end = source.index('    SERVICE_DESCRIPTIONW desc', start)
mock = r"""
#include <cassert>
#include <string>
using HKEY = void*;
struct ScHandle { void* h; operator bool()const{return h!=nullptr;} };
struct SERVICE_STATUS_PROCESS { int dwCurrentState; };
enum { ERROR_SUCCESS=0,ERROR_FILE_NOT_FOUND=2,ERROR_ACCESS_DENIED=5,SERVICE_STOPPED=1,
       ERROR_SERVICE_DOES_NOT_EXIST=1060,ERROR_SERVICE_MARKED_FOR_DELETE=1072 };
int state, keyStatus, removed, created, changed, lastError, pending, openError;
#define OpenServiceW(...) (lastError=openError,openError?nullptr:&state)
#define RegOpenKeyExW(...) keyStatus
#define RegCloseKey(...) 0
#define CloseServiceHandle(...) 0
#define DeleteService(...) (++removed)
#define ChangeServiceConfigW(...) (++changed)
#define GetLastError() lastError
#define Sleep(...) 0
#define CreateServiceW(...) (++created,created<=pending?(lastError=1072,nullptr):&state)
bool queryServiceStatus(int, SERVICE_STATUS_PROCESS& s){s.dwCurrentState=state;return true;}
int run(int current,int reg,int absent=0,int delay=0){
    state=current; keyStatus=reg; openError=absent; pending=delay;
    removed=created=changed=0;
"""
checks = r"""
    return 0;
}
int main(){
    assert(run(1,2)==0 && removed==1 && created==1 && !changed);
    assert(run(1,0)==0 && !removed && !created && changed);
    assert(run(4,2)==0 && !removed && !created);
    assert(run(1,5)==0 && !removed && !created);
    assert(run(1,2,5)==2 && !removed && !created);
    assert(run(1,2,1060)==0 && !removed && created==1);
    assert(run(1,2,0,3)==0 && removed==1 && created==4);
    assert(run(1,2,0,50)==7 && removed==1 && created==30);
}
"""
with tempfile.TemporaryDirectory() as folder:
    cpp = Path(folder)/'service_test.cpp'
    cpp.write_text(mock + source[start:end] + checks,encoding='utf8')
    exe = cpp.with_suffix('.exe')
    subprocess.run(['g++','-std=c++20',str(cpp),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
    print('8 simulated service registration scenarios passed')
