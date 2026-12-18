#pragma once

// Mostra a tela de clima de 3 dias por cima da carinha.
// payload (enviado pelo servidor): "Cidade|Hoje,22,31,20,63|Sex,23,33,10,53|Sab,21,28,60,81"
void WeatherScreen_ShowFromServer(const char* payload);

// Antigo gatilho por palavra-chave (nao faz mais nada; mantido para compilar sem mexer no application.cc).
void WeatherScreen_MaybeShow(const char* spoken_text);

// Consulta a API Open-Meteo diretamente (gratuita, sem chave de API) e mostra a tela de 3 dias.
// Se city for nulo/vazio, usa a última cidade salva em NVS.
void WeatherScreen_FetchAndShow(const char* city);

// Mostra o último clima recebido/consultado. Se não houver dados em cache, consulta direto na Open-Meteo.
void WeatherScreen_ShowCached();

// Define a cidade fixa para a protecao de tela (idle saver).
// Se nao definido, usa a ultima cidade pesquisada como fallback.
void WeatherScreen_SetIdleCity(const char* city);

void WeatherScreen_ShowIdleSaver();
void WeatherScreen_Close();
