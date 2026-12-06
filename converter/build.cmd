@echo off
rem Builds dxasm.exe (assembles + validates DXIL text with dxcompiler.dll / dxil.dll from next to it)
rem and wavefix.exe (repairs a shader's declared wave width for GCN-class GPUs; see wavefix.cpp).
setlocal
pushd "%~dp0"
call ..\vc.cmd cl /nologo /O2 /EHsc /std:c++17 /W3 dxasm.cpp /Fe:dxasm.exe || goto fail
call ..\vc.cmd cl /nologo /O2 /EHsc /std:c++17 /W3 wavefix.cpp /Fe:wavefix.exe /link d3d12.lib || goto fail
popd
echo converter build ok
exit /b 0
:fail
popd
exit /b 1
