@echo off
rem 360convert: prepares your own Breath of the Wild for botw360 (tools\convert360\convert360.py says what it does).
setlocal
set "HERE=%~dp0"
where py >nul 2>nul
if %errorlevel%==0 (
  py -3 -I "%HERE%tools\convert360\convert360.py" %*
) else (
  python -I "%HERE%tools\convert360\convert360.py" %*
)
endlocal
