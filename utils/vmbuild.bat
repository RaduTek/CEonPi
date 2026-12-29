@echo off
rem Starts the build worker in the build VM (docs\automation.md). Leave the
rem window open; Ctrl+C or closing it stops the worker.
title CEonPi build worker
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0vmbuild.ps1"
pause
