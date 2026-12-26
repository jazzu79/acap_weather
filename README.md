# ACAP_Weather

Aplikacja ACAP (Axis Camera Application Platform) dla kamer AXIS (AXIS OS 11.x–12.x, `aarch64`), która pobiera aktualne dane pogodowe z [Open-Meteo](https://open-meteo.com/) i rysuje nakładkę (overlay) na strumieniu wideo przy użyciu `axoverlay` oraz Cairo.

## Funkcje

- Pobieranie aktualnej pogody (temperatura, wilgotność, zachmurzenie, wiatr, opis pogody po polsku) przez Open-Meteo (bez klucza API).
- Wyszukiwanie lokalizacji po nazwie miasta (geokodowanie Open-Meteo) lub współrzędnych `lat, lon`.
- Konfigurowalna nakładka wideo (`axoverlay` + Cairo): pozycja (4 narożniki), rozmiar czcionki, przezroczystość tła, włączanie/wyłączanie.
- Panel konfiguracyjny WWW (`html/index.html`) z podglądem statusu, postępu odświeżania i logów aplikacji.
- Automatyczne podbijanie wersji (`bump_version.sh`) oraz budowanie paczki `.eap` w Dockerze (`build.sh`).

## Wymagania do budowania

- Docker z obrazem `acap-native-sdk:aarch64`

## Budowanie

```bash
./build.sh
```

Opcjonalnie można wskazać konkretną wersję:

```bash
./build.sh --version=1.0.6
```

### Instalacja na kamerze (opcjonalnie)

Aby użyć flagi `./build.sh --install`, utwórz lokalny plik `.eap-install.cfg` (jest ignorowany przez Git):

```ini
axis_device_ip=<ADRES_IP_KAMERY>
user=<LOGIN>
password=<HASLO>
```

## Licencja

[MIT](LICENSE)
