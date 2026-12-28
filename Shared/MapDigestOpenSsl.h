#pragma once
#include "MapFormat.h"
namespace MapFormat {
// Linux validation adapter only. Qt/CNG adapters can implement the same
// DigestBackend contract without including or linking OpenSSL.
DigestBackend OpenSslBackend();
}
