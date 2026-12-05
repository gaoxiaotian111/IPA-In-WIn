#pragma once
// Declares a system service that is provided inside the client process.
// Argument: its Mach service name. Returns 0 when the device has no network.
enum { IPAServiceDeclare = 127 };
