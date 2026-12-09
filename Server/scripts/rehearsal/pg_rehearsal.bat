@echo off
rem Windows host + WSL2 REHEARSAL PostgreSQL cluster (single physical PC; NOT multi-PC, NOT HA).
rem A SEPARATE cluster: own data dir (pgdata-rehearsal), own port (55442). It never touches ./pgdata or 55432.
rem
rem   pg_rehearsal.bat init  HOST_IP GUEST_IP   create the cluster + role/db + HBA (fails if it already exists)
rem   pg_rehearsal.bat start                    start it
rem   pg_rehearsal.bat stop                     fast stop
rem   pg_rehearsal.bat hba   HOST_IP GUEST_IP   rewrite listen/ssl/HBA (e.g. after a WSL restart changes GUEST_IP).
rem                                             HBA is reloaded; listen_addresses/ssl need stop + start.
rem   pg_rehearsal.bat destroy                  stop + delete the rehearsal data and secrets (rollback).
rem                                             The original ./pgdata cluster is never touched.
rem
rem HOST_IP  = the Windows vEthernet (WSL) address the guest sees as its default gateway (`ip route` in WSL).
rem GUEST_IP = the current WSL eth0 address. Remote access: only GUEST_IP/32, database mmo_rehearsal,
rem            role mmo_rh, hostssl + scram-sha-256. Loopback (Windows-side services) uses scram-sha-256.
rem TLS: put server.crt/server.key (from the test CA) into pgdata-rehearsal\, run `hba`, then stop + start.
rem      Until the pair exists, ssl stays off and the hostssl line admits nobody.
rem Secrets: random passwords in pgdata-rehearsal-secrets\ (git-ignored by pgdata*/), made with a CSPRNG,
rem          never echoed and never passed on a command line. Nothing here is committed.
setlocal EnableExtensions
set ROOT=%~dp0..\..\..
set BIN=%ROOT%\third_party\pgsql\bin
set DATA=%ROOT%\pgdata-rehearsal
set PORT=55442
set SECRETS=%ROOT%\pgdata-rehearsal-secrets
set SUPW=%SECRETS%\super.pwfile
set RHPW=%SECRETS%\mmo_rh.pwfile

if /i "%~1"=="init" goto init
if /i "%~1"=="start" goto start
if /i "%~1"=="stop" goto stop
if /i "%~1"=="hba" goto hba
if /i "%~1"=="destroy" goto destroy
echo usage: pg_rehearsal.bat init^|start^|stop^|hba^|destroy
exit /b 2

:init
if "%~3"=="" (echo usage: init HOST_IP GUEST_IP & exit /b 2)
if exist "%DATA%" (echo pgdata-rehearsal already exists; use destroy first & exit /b 1)
if not exist "%SECRETS%" mkdir "%SECRETS%"
call :genpw "%SUPW%" || exit /b 1
call :genpw "%RHPW%" || exit /b 1
"%BIN%\initdb.exe" -D "%DATA%" -U postgres --pwfile="%SUPW%" -A scram-sha-256 -E UTF8 --no-locale >nul || exit /b 1
call :writeconf %2 %3 || exit /b 1
call :start || exit /b 1
set /p PGPASSWORD=<"%SUPW%"
rem psql reads the role password itself from the file (backtick `type`); it is never on a command line.
(echo \set rhpw `type "%RHPW%"` & echo CREATE ROLE mmo_rh LOGIN PASSWORD :'rhpw'; & echo CREATE DATABASE mmo_rehearsal OWNER mmo_rh;) | "%BIN%\psql.exe" -q -h 127.0.0.1 -p %PORT% -U postgres -d postgres -v ON_ERROR_STOP=1 >nul || exit /b 1
set PGPASSWORD=
echo rehearsal cluster ready on port %PORT%
exit /b 0

:genpw
powershell -NoProfile -Command "$b=New-Object byte[] 24;[Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($b);[IO.File]::WriteAllText('%~1',[Convert]::ToBase64String($b))"
exit /b %ERRORLEVEL%

:hba
if "%~3"=="" (echo usage: hba HOST_IP GUEST_IP & exit /b 2)
call :writeconf %2 %3 || exit /b 1
"%BIN%\pg_ctl.exe" -D "%DATA%" reload >nul
exit /b %ERRORLEVEL%

:writeconf
> "%DATA%\postgresql.auto.conf" (
  echo listen_addresses = '127.0.0.1,%~1'
  echo port = %PORT%
  echo password_encryption = 'scram-sha-256'
)
if exist "%DATA%\server.crt" if exist "%DATA%\server.key" (
  >> "%DATA%\postgresql.auto.conf" echo ssl = on
  >> "%DATA%\postgresql.auto.conf" echo ssl_cert_file = 'server.crt'
  >> "%DATA%\postgresql.auto.conf" echo ssl_key_file = 'server.key'
)
> "%DATA%\pg_hba.conf" (
  echo # TYPE   DATABASE       USER      ADDRESS          METHOD
  echo host     all            postgres  127.0.0.1/32     scram-sha-256
  echo host     mmo_rehearsal  mmo_rh    127.0.0.1/32     scram-sha-256
  echo hostssl  mmo_rehearsal  mmo_rh    %~2/32           scram-sha-256
)
exit /b 0

:start
"%BIN%\pg_ctl.exe" -D "%DATA%" -l "%DATA%\server.log" -w start >nul
exit /b %ERRORLEVEL%

:stop
"%BIN%\pg_ctl.exe" -D "%DATA%" -m fast -w stop >nul
exit /b %ERRORLEVEL%

:destroy
if exist "%DATA%\postmaster.pid" "%BIN%\pg_ctl.exe" -D "%DATA%" -m fast -w stop >nul
if exist "%DATA%" rmdir /s /q "%DATA%"
if exist "%SECRETS%" rmdir /s /q "%SECRETS%"
echo rehearsal cluster removed
exit /b 0
