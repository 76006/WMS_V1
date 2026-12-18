#pragma once

class QHttpServer;
class LanDatabase;
void registerWebApi(QHttpServer &http, LanDatabase &database);
