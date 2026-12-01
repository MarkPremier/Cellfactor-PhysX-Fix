@echo off
rem CellFactor PhysX fix: let Reality.exe use 4 GB (needed for GPU fluids). See Enable-4GB.ps1.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Enable-4GB.ps1"
