#pragma once

#include <esp_err.h>

/** Startet den HTTP-Server (Port 80) mit Weboberfläche und JSON-API. Mehrfachaufruf ist harmlos. */
esp_err_t web_server_start();
