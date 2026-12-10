#pragma once

// Mostra a tela de clima de 3 dias por cima da carinha.
// payload (enviado pelo servidor): "Cidade|Hoje,22,31,20,63|Sex,23,33,10,53|Sab,21,28,60,81"
void WeatherScreen_ShowFromServer(const char* payload);

// Antigo gatilho por palavra-chave (nao faz mais nada; mantido para compilar sem mexer no application.cc).
void WeatherScreen_MaybeShow(const char* spoken_text);

void WeatherScreen_ShowIdleSaver();
void WeatherScreen_Close();
