@echo off
setlocal
pushd "%~dp0" || exit /b 2

set "tunnel=tunnel.exe"
if not exist "%tunnel%" set "tunnel=build\Release\tunnel.exe"
if not exist "%tunnel%" (
    echo Could not find tunnel.exe next to this launcher or in build\Release. 1>&2
    set "result=2"
    goto done
)
if not exist "tunnel.ini" (
    echo Copy tunnel.example.ini to tunnel.ini next to this launcher and fill it in. 1>&2
    set "result=2"
    goto done
)

".\%tunnel%" join --config "tunnel.ini"
set "result=%ERRORLEVEL%"

:done
popd
pause
exit /b %result%
