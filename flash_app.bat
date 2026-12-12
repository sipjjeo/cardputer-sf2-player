@echo off
setlocal
set PORT=%1
if "%PORT%"=="" set PORT=COM8
echo.
echo  Cardputer-ADV SF2 Player - flashing app to %PORT%
echo.
python -m esptool -p %PORT% -b 921600 --chip esp32s3 write_flash 0x8000 firmware\partition-table.bin 0x10000 firmware\cardputer_sf2_player.bin
if errorlevel 1 goto fail
python -m esptool -p %PORT% --chip esp32s3 run
echo.
echo  Done. Open a serial monitor at 115200 baud to see the boot log.
echo  The sound bank (0x210000) is NOT written by this script - use the bank tool.
echo.
pause
exit /b 0

:fail
echo.
echo  Flash failed. Check the COM port (Device Manager) and the USB cable.
echo.
pause
exit /b 1
