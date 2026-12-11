@echo off
setlocal EnableExtensions
cd /d "%~dp0"
if not exist "iso_path.txt" (
  echo iso_path.txt ausente. Rode o instalador.
  pause
  exit /b 1
)
set "ISO="
set /p ISO=<"iso_path.txt"
if not exist "%ISO%" (
  echo ISO/pasta nao encontrada: %ISO%
  pause
  exit /b 1
)
set "PY=%~dp0toolchain\python\python.exe"
if not exist "%PY%" set "PY=python"
set "MODE="
if exist "%~dp0toolchain\prebuilt\ps2run.exe" set "MODE=--prebuilt"
set "ARGS="
if exist "%~dp0build_args.txt" set /p ARGS=<"build_args.txt"
echo ============================================================
echo  Compilando o Naruto 5 (4 jobs). Nao feche esta janela.
echo  O progresso aparece abaixo; pode levar de 5 a 15 minutos.
echo ============================================================
"%PY%" "scripts\port_win.py" naruto "%ISO%" --no-explore --jobs 4 %MODE% %ARGS%
set "RC=%ERRORLEVEL%"
echo.
if not "%RC%"=="0" (
  echo FALHOU com codigo %RC%. Veja as mensagens acima.
  echo Se precisar, rode diagnostico.bat e envie o log.
) else (
  echo CONCLUIDO. Rode jogar.bat.
)
pause
exit /b %RC%
