@echo off
set JAVA_HOME=C:\Program Files\Java\jdk-27
set PATH=%JAVA_HOME%\bin;%PATH%
"C:\Users\avish\Downloads\RE\ghidra_12.1.4_PUBLIC_20260921\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat" "%~dp0proj" infamous -process eboot.elf -noanalysis -readOnly -scriptPath "%~dp0scripts" -postScript %* > "%~dp0script.log" 2>&1
