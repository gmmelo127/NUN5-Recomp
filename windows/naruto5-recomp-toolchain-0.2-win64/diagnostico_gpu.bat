@echo off
setlocal EnableExtensions
cd /d "%~dp0"
if not exist "games\naruto" mkdir "games\naruto"
set "PS2_GPU_PROFILE=0,999999,%~dp0games\naruto\gpu_profile.txt"
set "PS2_PERF=1"
echo [diag] perfil de GPU em games\naruto\gpu_profile.txt
echo [diag] jogue ~1 minuto e feche a janela.
call "%~dp0jogar.bat" %*
