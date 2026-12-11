<img src="apps/id7_cockpit_plus/icon.png" width="76" align="right" alt="Cockpit+">

# Cockpit+ dla BMW iDrive 7 (`id7_cockpit_plus`)

**Rozszerzenie cyfrowego zestawu wskaźników KOMBI4 i wyświetlacza HUD w BMW iDrive 7 (MGU).**

Cockpit+ to otwarte oprogramowanie do nawigacji FullView i dodatkowych wskazań kokpitu. Aplikacja odczytuje telemetrię UDS wyłącznie do odczytu. Interfejs aplikacji jest po polsku, a teksty wyświetlane na zestawie wskaźników i HUD są domyślnie po polsku; można je przełączyć na angielski.

> [!NOTE]
> Wersja `0.9.30` dodaje wskazówki dojazdu dla Waze z kartami manewru i ETA, diagnostykę Waze bezpośrednio w zakładce Telemetria i diagnostyka oraz poprawia priorytet źródeł nawigacji. Polski pozostaje domyślnym językiem interfejsu, a funkcje obrazu CarPlay, mapy, wskaźników oraz HUD są przeznaczone dla BMW iDrive 7 z MGU i KOMBI4. Przed instalacją lub konfiguracją wykonaj kopię ustawień samochodu. Nie odinstalowuj `mgu-store` ani `mgu-deploy`.

## Funkcje

- **Trzy tryby mapy zestawu wskaźników:** FullView z płynnym wygaszaniem krawędzi, mała mapa w fabrycznym polu `0x100` z widżetami Cockpit+ oraz tryb fabryczny z mapą i kartą BC BMW.
- **Cyfrowy prędkościomierz GPU:** wybór kroju sportowego lub fabrycznego, cztery rozmiary oraz korekta wskazania względem prędkościomierza BMW.
- **Prawy widżet BC:** multimedia z wieloma źródłami (CarPlay, Android Auto, Bluetooth, USB, Radio FM/DAB) z okładką albumu/stacji i tekstem, dane podróży (konfigurowalny rozmiar przebiegu całkowitego i dynamiczny tryb podróży) i napędu, ciśnienie oraz temperatura opon, alerty i prognoza końca ładowania hybrydy plug-in.
- **Karta manewru i ETA:** regulacja rozmiaru, tła, wyrównania, odległości wyświetlenia i położenia.
- **Studio położenia elementów:** niezależne przesuwanie wskazań zestawu wskaźników i HUD.
- **HUD:** nawigacja, dane samochodu i odstęp od poprzedzającego pojazdu. Tryb nawigacji może ustąpić fabrycznej mapie skrzyżowania.
- **Automatyczne dopasowanie do pojazdu:** obsługa BEV, PHEV i aut spalinowych, danych temperatury, biegu, akumulatorów oraz hamowania i rekuperacji.

## Zawartość źródła MGU Store

Repozytorium buduje paczki z aktualnych źródeł Roberta Nisipeanu z [`robertnisipeanu/idrive-apps`](https://github.com/robertnisipeanu/idrive-apps), ale zachowuje własną numerację wersji dystrybuowanych przez Cockpit+, tak aby MGU Store rozpoznawał je jako aktualizacje istniejących instalacji.

| Komponent | Rodzaj | Wersja | Zastosowanie |
| --- | --- | --- | --- |
| `cluster-render` | Narzędzie | `2.9.10` (upstream `0.9.4`) | Renderowanie warstw zestawu wskaźników i HUD, tekst GPU oraz wygaszanie krawędzi mapy |
| `waze-on-cluster` | Narzędzie | `2.9.8` (upstream `0.15.2`) | FullView `1632x720`, diagnostyka ekstraktora Waze i projekcja na zestaw wskaźników oraz HUD |
| `robertn_waze_cluster` | Aplikacja opcjonalna | `0.6.18` (upstream `0.7.0`) | Panel sterowania i diagnostyki „Maps on cluster” |
| `cockpit-fullview` | Narzędzie | `1.1.0` | Konfiguracja trybu FullView i naprawa konfliktujących ustawień |
| `id7_cockpit_plus` | Aplikacja | `0.9.30` | Menu, widżety zestawu wskaźników i HUD |

## Instalacja z MGU Store

1. Połącz samochód z Wi-Fi lub hotspotem i otwórz **MGU Store → Sources (Źródła)**.
2. Dodaj źródło typu **Releases**:

   ```text
   bmw-apps/cockpit-plus-pl
   ```

3. Zainstaluj **Cockpit+**. MGU Store powinien rozwiązać zależności `cluster-render`, `waze-on-cluster` i `cockpit-fullview`.
4. Jeśli używasz aplikacji **Maps on cluster**, instaluj ją osobno z jej źródła.
5. Uruchom ponownie iDrive, przytrzymując pokrętło głośności przez około 30 sekund.

Jeśli wcześniej używałeś innego źródła zawierającego `cluster-render` lub `waze-on-cluster`, pozostaw aktywne tylko jedno źródło dostarczające te komponenty na czas aktualizacji. Nie usuwaj `mgu-store` ani `mgu-deploy`.

## Język kokpitu

Menu Cockpit+ jest po polsku. W menu **Ogólne → Język tekstów kokpitu** wybierz:

- **Angielski** — ustawienie domyślne;
- **Polski** — polskie etykiety i komunikaty na zestawie wskaźników oraz HUD.

Zmiana dotyczy tekstów graficznych wyświetlanych w kokpicie. Jednostki i progi temperatury konfiguruje się osobno w ustawieniach.

## Budowanie i weryfikacja

Wymagany jest Python 3 oraz Node.js. Do lokalnego pakietu testowego użyj stub-SDK:

```sh
python3 vendor/cauliflowermossgrape-idrive7-apps/kit/tools/build.py --app-root . --language en --stub-sdk id7_cockpit_plus
```

Uruchom testy repozytorium i narzędzia FullView:

```sh
REQUIRE_DIST=1 node test/run_tests.js
node test/fullview_companion_test.js
```

Podgląd pulpitu uruchom poleceniem:

```sh
npm run bench
```

## Licencje i podziękowania

- `id7_cockpit_plus`, `waze-on-cluster` i `robertn_waze_cluster`: GPL-3.0-only / GPL-3.0-or-later.
- Klient i protokół `cluster-render`: MPL-2.0; usługa: GPL-3.0-or-later.
- `mgu-render`: GPL-3.0 / MIT.
- Projekt korzysta z pracy [`chyiz/idrive7-cluster-plus`](https://github.com/chyiz/idrive7-cluster-plus), [`cauliflowermossgrape/idrive7-apps`](https://github.com/cauliflowermossgrape/idrive7-apps), [`robertnisipeanu/idrive-apps`](https://github.com/robertnisipeanu/idrive-apps) i [`robertnisipeanu/mgu-store`](https://github.com/robertnisipeanu/mgu-store).
