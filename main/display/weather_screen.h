#pragma once

// Chame com o texto que o usuario falou (STT). Se ele pedir clima/previsao,
// busca a previsao de 3 dias e mostra uma tela por cima da carinha por alguns segundos.
void WeatherScreen_MaybeShow(const char* spoken_text);
