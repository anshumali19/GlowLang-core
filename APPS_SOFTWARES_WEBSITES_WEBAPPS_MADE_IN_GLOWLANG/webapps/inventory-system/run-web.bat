@echo off
cd /d "%~dp0"
start "" http://localhost:8080
glowlang server.glow
pause
