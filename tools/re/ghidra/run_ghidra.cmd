@echo off
set JAVA_HOME=C:\Program Files\Java\jdk-27
set PATH=%JAVA_HOME%\bin;%PATH%
"C:\Users\avish\Downloads\RE\ghidra_12.1.4_PUBLIC_20260921\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat" "%~dp0proj" infamous -import "%~dp0eboot.elf" -overwrite -processor x86:LE:64:default -cspec gcc -analysisTimeoutPerFile 7200 -max-cpu 12 > "%~dp0analyze.log" 2>&1
