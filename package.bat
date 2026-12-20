@echo off
setlocal
rem Full package build: compile the extension, build sdist+wheel, retag.
call "%~dp0build_ext.bat" || exit /b 1
uv build || exit /b 1
python "%~dp0retag_wheel.py" || exit /b 1
echo.
echo Done. Upload with:
echo   py -m twine upload --repository testpypi dist/*
