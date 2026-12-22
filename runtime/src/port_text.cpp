// The port's own texts in the game's languages (port_text.h). One line per text, its languages in the order of the enum, divided by |.
// Words the game has too (fire, reload, controls ..) are the ones its own menus use in that language. In hints, {L} {R} are the pictures of the two
// hands' buttons and {CW} {CCW} the arrows; kbm.cpp puts the game's marks there.
#include "port_text.h"
#include "runtime.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <strings.h>
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#endif

static const char* const table[] = {
    // ---- the menus
    "PC SETTINGS|RÉGLAGES PC|IMPOSTAZIONI PC|PC-EINSTELLUNGEN|AJUSTES DE PC|PC-INSTELLINGEN|DEFINIÇÕES DO PC|PC-INDSTILLINGER|PC-ASETUKSET|PC-INNSTILLINGER|USTAWIENIA PC|PC-INSTÄLLNINGAR|НАСТРОЙКИ ПК|PC設定|PC 설정|PC設定",
    "Settings of the PC version|Modifier les réglages de la version PC|Modifica le impostazioni della versione PC|Einstellungen der PC-Version ändern.|Cambiar los ajustes de la versión para PC|De instellingen van de pc-versie aanpassen|Alterar as definições da versão para PC|Skift indstillinger for pc-versionen|Muuta PC-version asetuksia|Endre innstillingene for PC-versjonen|Zmień ustawienia wersji PC|Ändra inställningar för PC-versionen|Изменить настройки версии для ПК|PC版の設定変更|PC 버전 설정 변경|變更PC版的設定。",
    "GRAPHICS|GRAPHISMES|GRAFICA|GRAFIK|GRÁFICOS|GRAFISCH|GRÁFICOS|GRAFIK|GRAFIIKKA|GRAFIKK|GRAFIKA|GRAFIK|ГРАФИКА|グラフィック設定|그래픽 설정|畫面設定",
    "Display mode, resolution, MSAA, frame rate and field of view|Mode d'affichage, résolution, MSAA, images par seconde et champ de vision|Modalità schermo, risoluzione, MSAA, frequenza dei fotogrammi e campo visivo|Anzeigemodus, Auflösung, MSAA, Bildrate und Sichtfeld ändern.|Modo de pantalla, resolución, MSAA, fotogramas por segundo y campo de visión|Weergavemodus, resolutie, MSAA, beeldsnelheid en gezichtsveld|Modo de ecrã, resolução, MSAA, fotogramas por segundo e campo de visão|Skærmtilstand, opløsning, MSAA, billedhastighed og synsfelt|Näyttötila, tarkkuus, MSAA, kuvataajuus ja näkökenttä|Skjermmodus, oppløsning, MSAA, bildefrekvens og synsfelt|Tryb ekranu, rozdzielczość, MSAA, liczba klatek i pole widzenia|Skärmläge, upplösning, MSAA, bildfrekvens och synfält|Экран, разрешение, MSAA, частота кадров и обзор|画面モード、解像度、MSAA、フレームレート、視野角|화면 모드, 해상도, MSAA, 프레임 속도, 시야각|顯示模式、解析度、MSAA、影格率與視野。",
    "POST PROCESSING|POST-TRAITEMENT|POST-ELABORAZIONE|NACHBEARBEITUNG|POSPROCESADO|NABEWERKING|PÓS-PROCESSAMENTO|EFTERBEHANDLING|JÄLKIKÄSITTELY|ETTERBEHANDLING|POSTPROCESSING|EFTERBEHANDLING|ПОСТОБРАБОТКА|ポストエフェクト|후처리 효과|後製特效",
    "Change the resolution of the post effects, and switch single ones off|Modifier la résolution des effets de post-traitement et les désactiver un par un|Modifica la risoluzione degli effetti e disattivali singolarmente|Auflösung der Effekte ändern und einzelne abschalten.|Cambiar la resolución de los efectos y desactivarlos uno a uno|De resolutie van de effecten aanpassen en ze afzonderlijk uitschakelen|Alterar a resolução dos efeitos e desligá-los um a um|Skift effekternes opløsning, og slå dem fra enkeltvis|Muuta tehosteiden tarkkuutta ja poista niitä käytöstä yksitellen|Endre oppløsningen på effektene, og slå dem av enkeltvis|Zmień rozdzielczość efektów i wyłączaj je pojedynczo|Ändra effekternas upplösning och stäng av dem en och en|Изменить разрешение эффектов и отключить ненужные|エフェクトの解像度変更と個別のオン・オフ|효과의 해상도 변경 및 개별 켜기/끄기|變更特效的解析度，或個別關閉特效。",
    "MOUSE AND KEYBOARD|SOURIS ET CLAVIER|MOUSE E TASTIERA|MAUS UND TASTATUR|RATÓN Y TECLADO|MUIS EN TOETSENBORD|RATO E TECLADO|MUS OG TASTATUR|HIIRI JA NÄPPÄIMISTÖ|MUS OG TASTATUR|MYSZ I KLAWIATURA|MUS OCH TANGENTBORD|МЫШЬ И КЛАВИАТУРА|マウスとキーボード|마우스 및 키보드|滑鼠與鍵盤",
    "Change the controls|Modifier les commandes|Modifica i controlli|Steuerung ändern.|Cambiar los controles|De besturing aanpassen|Alterar os controlos|Skift styring|Muuta ohjauskomentoja|Endre kontrollene|Zmień sterowanie|Ändra kontrollerna|Изменить управление|操作設定の変更|컨트롤 설정 변경|變更操作方式。",
    "CONTROLLER|MANETTE|CONTROLLER|CONTROLLER|MANDO|CONTROLLER|COMANDO|CONTROLLER|OHJAIN|HÅNDKONTROLL|KONTROLER|HANDKONTROLL|КОНТРОЛЛЕР|コントローラ|컨트롤러|遊戲手把",
    "Turn vibration off, and choose how quickly the view follows the stick|Désactiver les vibrations et choisir la vitesse de réaction de la vue au stick|Disattiva la vibrazione e scegli la rapidità di risposta della visuale|Vibration abschalten und wählen, wie schnell die Sicht dem Stick folgt.|Desactivar la vibración y elegir la rapidez con que la vista sigue al stick|Trillen uitschakelen en kiezen hoe snel het beeld de stick volgt|Desligar a vibração e escolher a rapidez com que a vista segue o stick|Slå vibration fra, og vælg, hvor hurtigt udsynet følger styrepinden|Poista värinä käytöstä ja valitse, miten nopeasti näkymä seuraa sauvaa|Slå av vibrasjon, og velg hvor raskt utsikten følger stikken|Wyłącz wibracje i wybierz, jak szybko widok podąża za drążkiem|Stäng av vibration och välj hur snabbt vyn följer spaken|Вибрация и скорость реакции обзора на стик|振動のオン・オフと、スティックに対する視点の反応速度|진동 끄기 및 스틱에 대한 시점 반응 속도 선택|關閉震動，並選擇視角跟隨類比搖桿的速度。",
    "LANGUAGE|LANGUE|LINGUA|SPRACHE|IDIOMA|TAAL|IDIOMA|SPROG|KIELI|SPRÅK|JĘZYK|SPRÅK|ЯЗЫК|言語|언어|語言",
    "Change the language of the game|Modifier la langue du jeu|Modifica la lingua del gioco|Sprache des Spiels ändern.|Cambiar el idioma del juego|De taal van het spel aanpassen|Alterar o idioma do jogo|Skift spillets sprog|Muuta pelin kieltä|Endre språket i spillet|Zmień język gry|Ändra spelets språk|Изменить язык игры|ゲームの言語の変更|게임 언어 변경|變更遊戲的語言。",
    "BACK|RETOUR|INDIETRO|ZURÜCK|ATRÁS|TERUG|VOLTAR|TILBAGE|TAKAISIN|TILBAKE|WSTECZ|TILLBAKA|НАЗАД|戻る|뒤로|返回",
    "QUIT TO DESKTOP|QUITTER LE JEU|ESCI DAL GIOCO|SPIEL BEENDEN|SALIR DEL JUEGO|SPEL AFSLUITEN|SAIR DO JOGO|AFSLUT SPILLET|LOPETA PELI|AVSLUTT SPILLET|WYJDŹ Z GRY|AVSLUTA SPELET|ВЫЙТИ ИЗ ИГРЫ|ゲームを終了|게임 종료|結束遊戲",
    "Close the game and return to Windows|Fermer le jeu et revenir à Windows|Chiudi il gioco e torna a Windows|Spiel schließen und zu Windows zurückkehren.|Cerrar el juego y volver a Windows|Het spel sluiten en terugkeren naar Windows|Fechar o jogo e voltar ao Windows|Luk spillet, og vend tilbage til Windows|Sulje peli ja palaa Windowsiin|Lukk spillet og gå tilbake til Windows|Zamknij grę i wróć do systemu Windows|Stäng spelet och återgå till Windows|Закрыть игру и вернуться в Windows|ゲームを終了してWindowsに戻る|게임을 닫고 Windows로 돌아가기|關閉遊戲並返回Windows。",
    "Are you sure you want to close the game?|Voulez-vous vraiment fermer le jeu ?|Vuoi davvero chiudere il gioco?|Möchten Sie das Spiel wirklich beenden?|¿Seguro que quieres cerrar el juego?|Weet je zeker dat je het spel wilt afsluiten?|Tens a certeza de que queres fechar o jogo?|Er du sikker på, at du vil lukke spillet?|Haluatko varmasti sulkea pelin?|Er du sikker på at du vil lukke spillet?|Czy na pewno chcesz zamknąć grę?|Vill du verkligen stänga spelet?|Вы действительно хотите закрыть игру?|ゲームを終了してもよろしいですか？|게임을 종료하시겠습니까?|確定要關閉遊戲嗎？",
    "OK|OK|OK|OK|ACEPTAR|OK|OK|OK|OK|OK|OK|OK|ОК|OK|확인|確定",
    "CANCEL|ANNULER|ANNULLA|ABBRECHEN|CANCELAR|ANNULEREN|CANCELAR|ANNULLER|PERUUTA|AVBRYT|ANULUJ|AVBRYT|ОТМЕНА|キャンセル|취소|取消",
    // ---- GRAPHICS, POST PROCESSING, CONTROLLER: 280 of the page's units for the name, about 180 for the value
    "DISPLAY MODE|MODE D'AFFICHAGE|MODALITÀ SCHERMO|ANZEIGEMODUS|MODO DE PANTALLA|WEERGAVEMODUS|MODO DE ECRÃ|SKÆRMTILSTAND|NÄYTTÖTILA|SKJERMMODUS|TRYB EKRANU|SKÄRMLÄGE|РЕЖИМ ЭКРАНА|画面モード|화면 모드|顯示模式",
    "RESOLUTION|RÉSOLUTION|RISOLUZIONE|AUFLÖSUNG|RESOLUCIÓN|RESOLUTIE|RESOLUÇÃO|OPLØSNING|TARKKUUS|OPPLØSNING|ROZDZIELCZOŚĆ|UPPLÖSNING|РАЗРЕШЕНИЕ|解像度|해상도|解析度",
    "MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA|MSAA",
    "FRAME RATE|IMAGES/SECONDE|FOTOGRAMMI/S|BILDRATE|FOTOGRAMAS/S|BEELDSNELHEID|FOTOGRAMAS/S|BILLEDHASTIGHED|KUVATAAJUUS|BILDEFREKVENS|LICZBA KLATEK|BILDFREKVENS|ЧАСТОТА КАДРОВ|フレームレート|프레임 속도|影格率",
    "FPS COUNTER|COMPTEUR FPS|CONTATORE FPS|FPS-ANZEIGE|CONTADOR DE FPS|FPS-TELLER|CONTADOR DE FPS|FPS-TÆLLER|FPS-LASKURI|FPS-TELLER|LICZNIK FPS|FPS-RÄKNARE|СЧЁТЧИК FPS|FPS表示|FPS 표시|FPS顯示",
    "ASPECT RATIO|FORMAT D'IMAGE|PROPORZIONI SCHERMO|SEITENVERHÄLTNIS|RELACIÓN DE ASPECTO|BEELDVERHOUDING|PROPORÇÃO DO ECRÃ|BILLEDFORMAT|KUVASUHDE|BILDEFORMAT|PROPORCJE OBRAZU|BILDFORMAT|ФОРМАТ ЭКРАНА|画面比率|화면 비율|畫面比例",
    "AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|AUTO|АВТО|自動|자동|自動",
    "FIELD OF VIEW|CHAMP DE VISION|CAMPO VISIVO|SICHTFELD|CAMPO DE VISIÓN|GEZICHTSVELD|CAMPO DE VISÃO|SYNSFELT|NÄKÖKENTTÄ|SYNSFELT|POLE WIDZENIA|SYNFÄLT|УГОЛ ОБЗОРА|視野角|시야각|視野",
    "WEAPON FOV|CHAMP ARME|CAMPO VISIVO ARMA|SICHTFELD WAFFE|CAMPO CON ARMA|GEZICHTSVELD WAPEN|CAMPO COM ARMA|SYNSFELT VÅBEN|NÄKÖKENTTÄ: ASE|SYNSFELT VÅPEN|POLE WIDZENIA: BROŃ|SYNFÄLT VAPEN|УГОЛ ДЛЯ ОРУЖИЯ|武器の視野角|무기 시야각|武器視野",
    "AIMING FOV|CHAMP EN VISÉE|CAMPO VISIVO MIRA|SICHTFELD ZIELEN|CAMPO AL APUNTAR|GEZICHTSVELD RICHTEN|CAMPO AO APONTAR|SYNSFELT SIGTE|NÄKÖKENTTÄ: TÄHTÄYS|SYNSFELT SIKTE|POLE WIDZENIA: CEL|SYNFÄLT SIKTE|УГОЛ В ПРИЦЕЛЕ|照準時の視野角|조준 시야각|瞄準視野",
    "SET FOV TO DEFAULT|CHAMPS DE VISION PAR DÉFAUT|CAMPI VISIVI PREDEFINITI|SICHTFELDER AUF STANDARD|CAMPOS DE VISIÓN PREDETERMINADOS|GEZICHTSVELD STANDAARD INSTELLEN|CAMPOS DE VISÃO PARA PADRÃO|SYNSFELTER TIL STANDARD|PALAUTA NÄKÖKENTÄN OLETUKSET|SETT SYNSFELT TIL STANDARD|DOMYŚLNE POLA WIDZENIA|ÅTERSTÄLL SYNFÄLTEN|УГЛЫ ОБЗОРА ПО УМОЛЧАНИЮ|視野角を初期設定に戻す|시야각 초기설정|視野恢復為預設",
    "MOTION BLUR|FLOU DE MOUVEMENT|SFOCATURA MOVIMENTO|BEWEGUNGSUNSCHÄRFE|DESENFOQUE MOV.|BEWEGINGSONSCHERPTE|DESFOQUE MOV.|BEVÆGELSESSLØR|LIIKE-EPÄTERÄVYYS|BEVEGELSESSLØR|ROZMYCIE RUCHU|RÖRELSEOSKÄRPA|РАЗМЫТИЕ ДВИЖЕНИЯ|モーションブラー|모션 블러|動態模糊",
    "DEPTH OF FIELD|PROFONDEUR DE CHAMP|PROFONDITÀ DI CAMPO|TIEFENSCHÄRFE|PROFUNDIDAD CAMPO|SCHERPTEDIEPTE|PROFUNDIDADE CAMPO|DYBDESKARPHED|SYVYYSTERÄVYYS|DYBDESKARPHET|GŁĘBIA OSTROŚCI|SKÄRPEDJUP|ГЛУБИНА РЕЗКОСТИ|被写界深度|피사계 심도|景深",
    "BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|BLOOM|СВЕЧЕНИЕ|ブルーム|블룸|泛光",
    "LENS REFLECTIONS|REFLETS D'OBJECTIF|RIFLESSI LENTE|LINSENREFLEXE|REFLEJOS DE LENTE|LENSREFLECTIES|REFLEXOS DE LENTE|LINSEREFLEKSER|LINSSIHEIJASTUKSET|LINSEREFLEKSER|REFLEKSY OBIEKTYWU|LINSREFLEXER|БЛИКИ ОБЪЕКТИВА|レンズの反射|렌즈 반사|鏡頭反光",
    "FILM GRAIN|GRAIN DU FILM|GRANA PELLICOLA|FILMKORN|GRANO DE PELÍCULA|FILMKORREL|GRÃO DE PELÍCULA|FILMKORN|FILMIRAKEISUUS|FILMKORN|ZIARNO FILMU|FILMKORN|ЗЕРНО ПЛЁНКИ|フィルムグレイン|필름 그레인|底片顆粒",
    "COLOR GRADING|ÉTALONNAGE|CORREZIONE COLORE|FARBKORREKTUR|CORRECCIÓN DE COLOR|KLEURCORRECTIE|CORRECÇÃO DE COR|FARVEKORREKTION|VÄRIMÄÄRITTELY|FARGEKORRIGERING|KOREKCJA KOLORÓW|FÄRGKORRIGERING|ЦВЕТОКОРРЕКЦИЯ|カラー補正|색 보정|色彩校正",
    "VIGNETTE|VIGNETTAGE|VIGNETTATURA|VIGNETTIERUNG|VIÑETEADO|VIGNETTERING|VINHETA|VIGNETTERING|VINJETOINTI|VIGNETTERING|WINIETOWANIE|VINJETTERING|ВИНЬЕТИРОВАНИЕ|周辺減光|비네트|暗角",
    "VIBRATION|VIBRATION|VIBRAZIONE|VIBRATION|VIBRACIÓN|TRILLEN|VIBRAÇÃO|VIBRATION|VÄRINÄ|VIBRASJON|WIBRACJE|VIBRATION|ВИБРАЦИЯ|振動|진동|震動",
    "INPUT DELAY|DÉLAI DE COMMANDE|RITARDO COMANDI|EINGABEVERZÖGERUNG|RETARDO DE ENTRADA|INVOERVERTRAGING|ATRASO DE ENTRADA|INPUTFORSINKELSE|SYÖTTEEN VIIVE|INNDATAFORSINKELSE|OPÓŹNIENIE|INMATNINGSFÖRDRÖJNING|ЗАДЕРЖКА ВВОДА|入力の遅延|입력 지연|輸入延遲",
    "ORIGINAL|ORIGINAL|ORIGINALE|ORIGINAL|ORIGINAL|ORIGINEEL|ORIGINAL|ORIGINAL|ALKUPER.|ORIGINAL|ORYGINAŁ|ORIGINAL|ОРИГИНАЛ|オリジナル|원본|原版",
    "REDUCED|RÉDUIT|RIDOTTO|REDUZIERT|REDUCIDO|BEPERKT|REDUZIDO|REDUCERET|PIENI|REDUSERT|MAŁE|MINSKAD|МАЛАЯ|低減|감소|降低",
    "ON|OUI|SÌ|EIN|SÍ|AAN|SIM|TIL|PÄÄLLÄ|PÅ|WŁ.|PÅ|ВКЛ.|オン|켜기|開",
    "OFF|NON|NO|AUS|NO|UIT|NÃO|FRA|POIS|AV|WYŁ.|AV|ВЫКЛ.|オフ|끄기|關",
    "DETAILED|DÉTAILLÉ|DETTAGLIATO|DETAILLIERT|DETALLADO|UITGEBREID|DETALHADO|DETALJERET|TARKKA|DETALJERT|SZCZEGÓŁY|DETALJERAD|ПОДРОБНО|詳細|자세히|詳細",
    "UNCAPPED|ILLIMITÉ|ILLIMITATO|UNBEGRENZT|SIN LÍMITE|ONBEPERKT|SEM LIMITE|UBEGRÆNSET|RAJATON|UBEGRENSET|BEZ LIMITU|OBEGRÄNSAD|БЕЗ ЛИМИТА|無制限|무제한|無限制",
    "CUTSCENE FRAME RATE|IMAGES/S CINÉMATIQUES|FOTOGRAMMI/S FILMATI|SEQUENZ-BILDRATE|FOTOGRAMAS/S ESCENAS|BEELDSNELHEID FILMPJES|FPS DAS CINEMÁTICAS|FPS I MELLEMSEKVENSER|VÄLIVIDEOIDEN FPS|FPS I MELLOMSEKVENSER|KLATKI W PRZERYWNIKACH|FPS I MELLANSEKVENSER|ЧАСТОТА КАДРОВ РОЛИКОВ|ムービーのフレームレート|컷신 프레임 속도|過場動畫影格率",
    "UNLOCKED|DÉBLOQUÉ|SBLOCCATO|FREI|DESBLOQUEADO|ONTGRENDELD|DESBLOQUEADO|ULÅST|VAPAA|ULÅST|ODBLOKOWANE|OLÅST|СВОБОДНО|解除|해제|不鎖定",
    "Above 30 frames a second some cutscenes may crash the game. Unlock the cutscene frame rate?|Au-delà de 30 images par seconde, certaines cinématiques peuvent faire planter le jeu. Débloquer les images par seconde des cinématiques ?|Oltre i 30 fotogrammi al secondo alcuni filmati possono causare il blocco del gioco. Sbloccare i fotogrammi dei filmati?|Über 30 Bildern pro Sekunde können manche Zwischensequenzen das Spiel abstürzen lassen. Bildrate der Zwischensequenzen freigeben?|Por encima de 30 fotogramas por segundo, algunas escenas pueden bloquear el juego. ¿Desbloquear los fotogramas de las escenas?|Boven 30 beelden per seconde kunnen sommige filmpjes het spel laten crashen. Beeldsnelheid van filmpjes ontgrendelen?|Acima de 30 fotogramas por segundo, algumas cinemáticas podem bloquear o jogo. Desbloquear os fotogramas das cinemáticas?|Over 30 billeder i sekundet kan nogle mellemsekvenser få spillet til at gå ned. Lås billedhastigheden i mellemsekvenser op?|Yli 30 kuvaa sekunnissa jotkin välivideot voivat kaataa pelin. Vapautetaanko välivideoiden kuvataajuus?|Over 30 bilder i sekundet kan noen mellomsekvenser få spillet til å krasje. Låse opp bildefrekvensen i mellomsekvenser?|Powyżej 30 klatek na sekundę niektóre przerywniki mogą zawiesić grę. Odblokować liczbę klatek w przerywnikach?|Över 30 bilder per sekund kan vissa mellansekvenser få spelet att krascha. Låsa upp bildfrekvensen i mellansekvenser?|При частоте выше 30 кадров в секунду некоторые ролики могут привести к сбою игры. Снять ограничение частоты кадров для роликов?|30フレーム/秒を超えると、一部のムービーでゲームがクラッシュする場合があります。ムービーのフレームレート制限を解除しますか？|초당 30프레임을 넘으면 일부 컷신에서 게임이 멈출 수 있습니다. 컷신 프레임 속도 제한을 해제하시겠습니까?|超過每秒30影格時，部分過場動畫可能導致遊戲當機。要解除過場動畫的影格率限制嗎？",
    "WINDOWED|FENÊTRE|FINESTRA|FENSTER|VENTANA|VENSTER|JANELA|VINDUE|IKKUNA|VINDU|OKNO|FÖNSTER|ОКНО|ウィンドウ|창 모드|視窗",
    "BORDERLESS|SANS BORDURE|SENZA BORDI|RANDLOS|SIN BORDES|RANDLOOS|SEM MARGENS|UDEN KANT|REUNATON|UTEN RAMME|BEZ RAMKI|UTAN RAM|БЕЗ РАМКИ|ボーダーレス|테두리 없음|無邊框",
    "FULLSCREEN|PLEIN ÉCRAN|SCHERMO INTERO|VOLLBILD|COMPLETA|SCHERMVULLEND|ECRÃ INTEIRO|FULD SKÆRM|KOKO NÄYTTÖ|FULLSKJERM|PEŁNY EKRAN|HELSKÄRM|ПОЛНЫЙ ЭКРАН|フルスクリーン|전체 화면|全螢幕",
    "MONITOR|ÉCRAN|MONITOR|MONITOR|MONITOR|MONITOR|MONITOR|SKÆRM|NÄYTTÖ|SKJERM|MONITOR|SKÄRM|МОНИТОР|モニター|모니터|螢幕",
    "HALF MONITOR|1/2 ÉCRAN|1/2 MONITOR|1/2 MONITOR|1/2 MONITOR|1/2 MONITOR|1/2 MONITOR|1/2 SKÆRM|1/2 NÄYTTÖ|1/2 SKJERM|1/2 MONITORA|1/2 SKÄRM|1/2 МОНИТОРА|モニターの1/2|모니터 1/2|螢幕1/2",
    // ---- MOUSE AND KEYBOARD: 330 units for the name
    "MOUSE SENSITIVITY|SENSIBILITÉ SOURIS|SENSIBILITÀ MOUSE|EMPFINDLICHKEIT MAUS|SENSIBILIDAD DEL RATÓN|GEVOELIGHEID MUIS|SENSIBILIDADE DO RATO|FØLSOMHED MUS|HIIREN HERKKYYS|MUSFØLSOMHET|CZUŁOŚĆ MYSZY|MUSENS KÄNSLIGHET|ЧУВСТВИТ-ТЬ МЫШИ|マウス感度|마우스 감도|滑鼠靈敏度",
    "AIM SENSITIVITY|SENSIBILITÉ EN VISÉE|SENSIBILITÀ MIRA|EMPFINDLICHKEIT ZIELEN|SENSIBILIDAD AL APUNTAR|GEVOELIGHEID RICHTEN|SENSIBILIDADE AO APONTAR|FØLSOMHED SIGTE|TÄHTÄYKSEN HERKKYYS|SIKTEFØLSOMHET|CZUŁOŚĆ CELOWANIA|SIKTETS KÄNSLIGHET|ЧУВСТВИТ-ТЬ ПРИЦЕЛА|照準時の感度|조준 감도|瞄準靈敏度",
    "VEHICLE SENSITIVITY|SENSIBILITÉ VÉHICULES|SENSIBILITÀ VEICOLI|EMPFINDLICHKEIT FAHRZEUG|SENSIBILIDAD EN VEHÍCULO|GEVOELIGHEID VOERTUIG|SENSIBILIDADE VEÍCULO|FØLSOMHED KØRETØJ|AJONEUVON HERKKYYS|KJØRETØYFØLSOMHET|CZUŁOŚĆ W POJEŹDZIE|FORDONETS KÄNSLIGHET|ЧУВСТВИТ-ТЬ ТЕХНИКИ|乗り物の感度|차량 감도|載具靈敏度",
    "INVERT MOUSE|INVERSER LA SOURIS|INVERTI MOUSE|MAUS UMKEHREN|INVERTIR RATÓN|MUIS OMDRAAIEN|INVERTER RATO|INVERTÉR MUS|KÄÄNTEINEN HIIRI|INVERTER MUS|ODWRÓĆ MYSZ|INVERTERA MUSEN|ИНВЕРСИЯ МЫШИ|マウスの反転|마우스 반전|滑鼠顛倒",
    "AIM|VISER|MIRA|ZIELEN|APUNTAR|RICHTEN|APONTAR|SIGT|TÄHTÄÄ|SIKT|CELOWANIE|SIKTA|ПРИЦЕЛИВАНИЕ|照準|조준|瞄準",
    "SPRINT|COURSE|CORSA|SPRINT|CARRERA RÁPIDA|SPRINTEN|CORRER|LØB|JUOKSE|SPURT|SPRINT|SPURT|БЫСТРЫЙ БЕГ|走る|질주|衝刺",
    "CROUCH|S'ACCROUPIR|ABBASSATI|HOCKEN|AGACHARSE|HURKEN|AGACHAR|KRYB|KYYRISTY|DUKK|KUCANIE|HUKA|ПРИСЕДАНИЕ|かがむ|웅크리기|蹲下",
    "SET TO DEFAULT|PAR DÉFAUT|IMPOSTAZIONI PREDEFINITE|AUF STANDARD|AJUSTES PREDETERMINADOS|STANDAARD INSTELLEN|DEFINIR PARA PADRÃO|ANGIV SOM STANDARD|PALAUTA OLETUKSET|SETT TIL STANDARD|USTAW DOMYŚLNIE|ÅTERSTÄLL|ПО УМОЛЧАНИЮ|初期設定に戻す|초기설정|恢復為預設",
    "TOGGLE|BASCULER|ATTIVA/DISATTIVA|UMSCHALTEN|ALTERNAR|WISSELEN|ALTERNAR|SKIFT|VAIHDA|VEKSLE|PRZEŁĄCZANIE|VÄXLA|ПЕРЕКЛЮЧАТЬ|切り替え|전환|切換",
    "HOLD|MAINTENIR|MANTIENI|HALTEN|MANTENER|VASTHOUDEN|MANTER|HOLD|PIDÄ POHJASSA|HOLD INNE|PRZYTRZYMANIE|HÅLL NED|УДЕРЖИВАТЬ|ホールド|홀드|按住",
    "PRESS A KEY|APPUYEZ SUR UNE TOUCHE|PREMI UN TASTO|TASTE DRÜCKEN|PULSA UNA TECLA|DRUK OP EEN TOETS|PREME UMA TECLA|TRYK PÅ EN TAST|PAINA NÄPPÄINTÄ|TRYKK PÅ EN TAST|NACIŚNIJ KLAWISZ|TRYCK PÅ EN TANGENT|НАЖМИТЕ КЛАВИШУ|キーを押してください|키를 누르십시오|請按任一鍵",
    "MOVE FORWARD|AVANCER|AVANTI|VORWÄRTS|AVANZAR|VOORUIT|AVANÇAR|FREM|ETEENPÄIN|FREMOVER|DO PRZODU|FRAMÅT|ВПЕРЁД|前進|전진|前進",
    "MOVE BACKWARD|RECULER|INDIETRO|RÜCKWÄRTS|RETROCEDER|ACHTERUIT|RECUAR|TILBAGE|TAAKSEPÄIN|BAKOVER|DO TYŁU|BAKÅT|НАЗАД|後退|후진|後退",
    "MOVE LEFT|ALLER À GAUCHE|SINISTRA|LINKS|IZQUIERDA|LINKS|ESQUERDA|VENSTRE|VASEMMALLE|VENSTRE|W LEWO|VÄNSTER|ВЛЕВО|左へ移動|왼쪽으로 이동|向左移動",
    "MOVE RIGHT|ALLER À DROITE|DESTRA|RECHTS|DERECHA|RECHTS|DIREITA|HØJRE|OIKEALLE|HØYRE|W PRAWO|HÖGER|ВПРАВО|右へ移動|오른쪽으로 이동|向右移動",
    "FIRE|TIRER|FUOCO|FEUERN|DISPARAR|SCHIETEN|DISPARAR|AFFYR VÅBEN|AMMU|AVFYR VÅPEN|STRZAŁ|AVFYRA VAPEN|ОГОНЬ|射撃|발사|射擊",
    "AIM / ZOOM|VISER / AGRANDIR|MIRA / ZOOM|ZIELEN / ZOOMEN|APUNTAR / ZOOM|RICHTEN / ZOOMEN|APONTAR / ZOOM|SIGT / ZOOM|TÄHTÄÄ / LÄHENNÄ|SIKT / ZOOM|CELOWANIE / ZBLIŻENIE|SIKTA / ZOOMA|ПРИЦЕЛ / ЗУМ|照準／ズーム|조준 / 줌|瞄準／縮放",
    "SECONDARY FIRE / DETONATE|TIR SECONDAIRE / EXPLOSION|FUOCO SEC. / DETONA|SEKUNDÄRFEUER / ZÜNDEN|DISPARO SEC. / DETONAR|TWEEDE VUUR / ONTSTEKEN|TIRO SEC. / DETONAR|SEKUNDÆR ILD / DETONÉR|TOISSIJAINEN TULI / RÄJÄYTÄ|SEKUNDÆR ILD / DETONER|STRZAŁ DODATK. / DETONUJ|SEKUNDÄR ELD / DETONERA|ДОП. ОГОНЬ / ВЗРЫВ|サブ射撃／起爆|보조 발사 / 폭파|次要射擊／引爆",
    "RELOAD / PICK UP WEAPON|RECHARGER / RAMASSER|RICARICA / RACCOGLI|NACHLADEN / AUFNEHMEN|RECARGAR / RECOGER|HERLADEN / OPPAKKEN|RECARREGAR / AP. ARMA|GENLAD / SAML OP|LATAA / POIMI|LADE OM / PLUKK OPP|PRZEŁADUJ / PODNIEŚ|LADDA OM / PLOCKA UPP|ПЕРЕЗАРЯДКА / ВЗЯТЬ|リロード／拾う|재장전 / 획득|裝填子彈／拾取",
    "USE / INTERACT|UTILISER|USA / INTERAGISCI|BENUTZEN|USAR / INTERACTUAR|GEBRUIKEN|USAR / INTERAGIR|BRUG|KÄYTÄ|BRUK|UŻYJ|ANVÄND|ИСПОЛЬЗОВАТЬ|使う|사용|使用",
    "SWITCH WEAPON|CHANGER D'ARME|CAMBIA ARMA|WAFFE WECHSELN|CAMBIAR ARMA|ANDER WAPEN|TROCAR ARMA|SKIFT VÅBEN|VAIHDA ASETTA|BYTT VÅPEN|ZMIANA BRONI|BYT VAPEN|СМЕНА ОРУЖИЯ|武器を交換|무기 교환|交換武器",
    "CROUCH / COVER|S'ACCROUPIR / COUVERT|ABBASSATI / COPERTURA|HOCKEN / DECKUNG|AGACHARSE / CUBRIRSE|HURKEN / DEKKING|AGACHAR / COBERTURA|KRYB / DÆKNING|KYYRISTY / SUOJAUDU|DUKK / DEKNING|KUCANIE / OSŁONA|HUKA / SKYDD|ПРИСЕСТЬ / УКРЫТИЕ|かがむ／カバー|웅크리기 / 엄폐|蹲下／掩護",
    "JUMP|SAUTER|SALTA|SPRINGEN|SALTAR|SPRINGEN|SALTAR|HOP|HYPPÄÄ|HOPP|SKOK|HOPPA|ПРЫЖОК|ジャンプ|점프|跳躍",
    "MELEE|CORPS À CORPS|CORPO A CORPO|NAHKAMPF|CUERPO A CUERPO|NABIJGEVECHT|CORPO-A-CORPO|NÆRKAMP|LÄHITAISTELU|NÆRKAMP|WALKA W ZWARCIU|NÄRSTRID|БЛИЖНИЙ БОЙ|近接戦闘|근접 전투|近身戰鬥",
    "SWITCH GRENADE|CHANGER DE GRENADE|CAMBIA GRANATA|GRANATE WECHSELN|CAMBIAR GRANADA|ANDERE GRANAAT|TROCAR GRANADA|SKIFT GRANAT|VAIHDA KRANAATTIA|BYTT GRANAT|ZMIANA GRANATU|BYT GRANAT|СМЕНА ГРАНАТЫ|グレネードを切り替え|수류탄 교체|切換手榴彈",
    "THROW GRENADE|LANCER UNE GRENADE|LANCIA GRANATA|GRANATE WERFEN|LANZAR GRANADA|GRANAAT GOOIEN|LANÇAR GRANADA|KAST GRANAT|HEITÄ KRANAATTI|KAST HÅNDGRANAT|RZUT GRANATEM|KASTA GRANAT|БРОСИТЬ ГРАНАТУ|グレネードを投げる|수류탄 투척|投擲手榴彈",
    "PRIMARY WEAPON|ARME PRINCIPALE|ARMA PRIMARIA|PRIMÄRWAFFE|ARMA PRINCIPAL|HOOFDWAPEN|ARMA PRINCIPAL|PRIMÆRT VÅBEN|ENSISIJAINEN ASE|HOVEDVÅPEN|BROŃ GŁÓWNA|PRIMÄRT VAPEN|ОСНОВНОЕ ОРУЖИЕ|メイン武器|주 무기|主要武器",
    "SIDEARM|ARME DE POING|PISTOLA|SEITENWAFFE|PISTOLA|HANDWAPEN|PISTOLA|HÅNDVÅBEN|KÄSIASE|HÅNDVÅPEN|BROŃ BOCZNA|HANDELDVAPEN|ПИСТОЛЕТ|ハンドガン|보조 무기|隨身武器",
    "HEAVY WEAPON|ARME LOURDE|ARMA PESANTE|SCHWERE WAFFE|ARMA PESADA|ZWAAR WAPEN|ARMA PESADA|TUNGT VÅBEN|RASKAS ASE|TUNGT VÅPEN|BROŃ CIĘŻKA|TUNGT VAPEN|ТЯЖЁЛОЕ ОРУЖИЕ|重火器|중화기|重型武器",
    "EXPLOSIVES|EXPLOSIFS|ESPLOSIVI|SPRENGSTOFF|EXPLOSIVOS|EXPLOSIEVEN|EXPLOSIVOS|SPRÆNGSTOF|RÄJÄHTEET|SPRENGSTOFF|ŁADUNKI WYBUCHOWE|SPRÄNGMEDEL|ВЗРЫВЧАТКА|爆薬|폭발물|炸藥",
    "KNIFE|COUTEAU|COLTELLO|MESSER|CUCHILLO|MES|FACA|KNIV|VEITSI|KNIV|NÓŻ|KNIV|НОЖ|ナイフ|칼|刀",
    "FLASHLIGHT|LAMPE TORCHE|TORCIA|TASCHENLAMPE|LINTERNA|ZAKLAMP|LANTERNA|LYGTE|TASKULAMPPU|LOMMELYKT|LATARKA|FICKLAMPA|ФОНАРЬ|ライト|손전등|手電筒",
    "SNIPER ZOOM IN|AGRANDIR LA LUNETTE|AUMENTA ZOOM MIRINO|ZIELFERNROHR HERAN|ACERCAR MIRA|VIZIER INZOOMEN|APROXIMAR MIRA|SIGTEKIKKERT: ZOOM IND|TARKKUUSKIVÄÄRI: LÄHENNÄ|KIKKERTSIKTE: ZOOM INN|LUNETA: PRZYBLIŻ|KIKARSIKTE: ZOOMA IN|ОПТИКА: ПРИБЛИЗИТЬ|スコープ拡大|조준경 확대|狙擊鏡放大",
    "SNIPER ZOOM OUT|RÉDUIRE LA LUNETTE|RIDUCI ZOOM MIRINO|ZIELFERNROHR WEG|ALEJAR MIRA|VIZIER UITZOOMEN|AFASTAR MIRA|SIGTEKIKKERT: ZOOM UD|TARKKUUSKIVÄÄRI: LOITONNA|KIKKERTSIKTE: ZOOM UT|LUNETA: ODDAL|KIKARSIKTE: ZOOMA UT|ОПТИКА: ОТДАЛИТЬ|スコープ縮小|조준경 축소|狙擊鏡縮小",
    "SHOW DIRECTION|INDIQUER LA DIRECTION|MOSTRA DIREZIONE|RICHTUNG ANZEIGEN|MOSTRAR DIRECCIÓN|RICHTING TONEN|MOSTRAR DIRECÇÃO|VIS RETNING|NÄYTÄ SUUNTA|VIS RETNING|POKAŻ KIERUNEK|VISA RIKTNING|ПОКАЗАТЬ НАПРАВЛЕНИЕ|方向を表示|방향 표시|顯示方向",
    "SHOW OBJECTIVES|AFFICHER LES OBJECTIFS|MOSTRA OBIETTIVI|ZIELE ANZEIGEN|MOSTRAR OBJETIVOS|DOELEN TONEN|MOSTRAR OBJECTIVOS|VIS MÅL|NÄYTÄ TAVOITTEET|VIS MÅL|POKAŻ CELE|VISA MÅL|ПОКАЗАТЬ ЦЕЛИ|目標を表示|목표 표시|顯示目的",
    "PAUSE|PAUSE|PAUSA|PAUSE|PAUSA|PAUZE|PAUSA|PAUSE|TAUKO|PAUSE|PAUZA|PAUS|ПАУЗА|ポーズ|일시 정지|暫停",
    "VEHICLE FIRE|VÉHICULE : TIRER|VEICOLO: FUOCO|FAHRZEUG: FEUERN|VEHÍCULO: DISPARAR|VOERTUIG: SCHIETEN|VEÍCULO: DISPARAR|KØRETØJ: AFFYR|AJONEUVO: AMMU|KJØRETØY: AVFYR|POJAZD: STRZAŁ|FORDON: AVFYRA|ТЕХНИКА: ОГОНЬ|乗り物：射撃|차량: 발사|載具：射擊",
    "VEHICLE SECONDARY FIRE|VÉHICULE : TIR SECONDAIRE|VEICOLO: FUOCO SEC.|FAHRZEUG: SEKUNDÄRFEUER|VEHÍCULO: DISPARO SEC.|VOERTUIG: TWEEDE VUUR|VEÍCULO: TIRO SEC.|KØRETØJ: SEKUNDÆR ILD|AJONEUVO: TOISSIJ. TULI|KJØRETØY: SEKUNDÆR ILD|POJAZD: STRZAŁ DODATK.|FORDON: SEKUNDÄR ELD|ТЕХНИКА: ДОП. ОГОНЬ|乗り物：サブ射撃|차량: 보조 발사|載具：次要射擊",
    "VEHICLE ZOOM|VÉHICULE : AGRANDIR|VEICOLO: ZOOM|FAHRZEUG: ZOOMEN|VEHÍCULO: ZOOM|VOERTUIG: ZOOMEN|VEÍCULO: ZOOM|KØRETØJ: ZOOM|AJONEUVO: LÄHENNÄ|KJØRETØY: ZOOM|POJAZD: ZBLIŻENIE|FORDON: ZOOMA|ТЕХНИКА: ЗУМ|乗り物：ズーム|차량: 줌|載具：縮放",
    "HANDBRAKE / EXO JUMP|FREIN À MAIN / SAUT EXO|FRENO A MANO / SALTO EXO|HANDBREMSE / EXO-SPRUNG|FRENO MANO / SALTO EXO|HANDREM / EXO-SPRONG|TRAVÃO MÃO / SALTO EXO|HÅNDBREMSE / EXO-HOP|KÄSIJARRU / EXO-HYPPY|HÅNDBREKK / EXO-HOPP|HAMULEC / SKOK EXO|HANDBROMS / EXO-HOPP|РУЧНИК / ПРЫЖОК ЭКЗО|ハンドブレーキ／EXOジャンプ|핸드 브레이크 / EXO 점프|手煞車／EXO跳躍",
    "EXO SPRINT|COURSE EXO|CORSA EXO|EXO-SPRINT|CARRERA EXO|EXO-SPRINT|CORRIDA EXO|EXO-LØB|EXO-JUOKSU|EXO-SPURT|SPRINT EXO|EXO-SPURT|БЕГ ЭКЗО|EXOダッシュ|EXO 질주|EXO衝刺",
    "VEHICLE CAMERA|CAMÉRA DU VÉHICULE|TELECAMERA VEICOLO|FAHRZEUGKAMERA|CÁMARA DEL VEHÍCULO|VOERTUIGCAMERA|CÂMARA DO VEÍCULO|KØRETØJETS KAMERA|AJONEUVON KAMERA|KJØRETØYKAMERA|KAMERA POJAZDU|FORDONSKAMERA|КАМЕРА ТЕХНИКИ|乗り物：カメラ|차량 카메라|載具視角",
    "TURRET LEFT|TOURELLE À GAUCHE|TORRETTA A SINISTRA|TURM LINKS|TORRETA IZQUIERDA|KOEPEL LINKS|TORRE À ESQUERDA|TÅRN TIL VENSTRE|TORNI VASEMMALLE|TÅRN TIL VENSTRE|WIEŻA W LEWO|TORN VÄNSTER|БАШНЯ ВЛЕВО|砲塔を左へ|포탑 왼쪽|砲塔向左",
    "TURRET RIGHT|TOURELLE À DROITE|TORRETTA A DESTRA|TURM RECHTS|TORRETA DERECHA|KOEPEL RECHTS|TORRE À DIREITA|TÅRN TIL HØJRE|TORNI OIKEALLE|TÅRN TIL HØYRE|WIEŻA W PRAWO|TORN HÖGER|БАШНЯ ВПРАВО|砲塔を右へ|포탑 오른쪽|砲塔向右",
    "LEAVE VEHICLE|QUITTER LE VÉHICULE|ESCI DAL VEICOLO|AUSSTEIGEN|SALIR DEL VEHÍCULO|UITSTAPPEN|SAIR DO VEÍCULO|FORLAD KØRETØJ|POISTU AJONEUVOSTA|FORLAT KJØRETØY|OPUŚĆ POJAZD|LÄMNA FORDONET|ПОКИНУТЬ ТЕХНИКУ|乗り物から降りる|차량에서 내리기|離開載具",
    // ---- keys. What most keyboards write in English (ENTER, ESC, CTRL, SHIFT ..) stays.
    "SPACE|ESPACE|SPAZIO|LEERTASTE|ESPACIO|SPATIE|ESPAÇO|MELLEMRUM|VÄLILYÖNTI|MELLOMROM|SPACJA|BLANKSTEG|ПРОБЕЛ|スペース|스페이스|空白鍵",
    "MOUSE|SOURIS|MOUSE|MAUS|RATÓN|MUIS|RATO|MUS|HIIRI|MUS|MYSZ|MUS|МЫШЬ|マウス|마우스|滑鼠",
    "WHEEL UP|MOLETTE HAUT|ROTELLA SU|MAUSRAD HOCH|RUEDA ARRIBA|MUISWIEL OMHOOG|RODA CIMA|HJUL OP|RULLA YLÖS|HJUL OPP|KÓŁKO W GÓRĘ|HJUL UPP|КОЛЕСО ВВЕРХ|ホイール上|휠 위로|滾輪向上",
    "WHEEL DOWN|MOLETTE BAS|ROTELLA GIÙ|MAUSRAD RUNTER|RUEDA ABAJO|MUISWIEL OMLAAG|RODA BAIXO|HJUL NED|RULLA ALAS|HJUL NED|KÓŁKO W DÓŁ|HJUL NED|КОЛЕСО ВНИЗ|ホイール下|휠 아래로|滾輪向下",
    "UP|HAUT|SU|HOCH|ARRIBA|OMHOOG|CIMA|OP|YLÖS|OPP|GÓRA|UPP|ВВЕРХ|上|위|上",
    "DOWN|BAS|GIÙ|RUNTER|ABAJO|OMLAAG|BAIXO|NED|ALAS|NED|DÓŁ|NED|ВНИЗ|下|아래|下",
    "LEFT|GAUCHE|SINISTRA|LINKS|IZQUIERDA|LINKS|ESQUERDA|VENSTRE|VASEN|VENSTRE|LEWO|VÄNSTER|ВЛЕВО|左|왼쪽|左",
    "RIGHT|DROITE|DESTRA|RECHTS|DERECHA|RECHTS|DIREITA|HØJRE|OIKEA|HØYRE|PRAWO|HÖGER|ВПРАВО|右|오른쪽|右",
    "ARROWS|FLÈCHES|FRECCE|PFEILE|FLECHAS|PIJLEN|SETAS|PILE|NUOLET|PILER|STRZAŁKI|PILAR|СТРЕЛКИ|矢印|화살표|方向鍵",
    // ---- the film's pause menu
    "LOADING|CHARGEMENT|CARICAMENTO|LADEN|CARGANDO|LADEN|A CARREGAR|INDLÆSER|LADATAAN|LASTER|WCZYTYWANIE|LADDAR|ЗАГРУЗКА|ロード中|로딩 중|載入中",
    "PAUSED|PAUSE|PAUSA|PAUSE|PAUSA|PAUZE|PAUSA|PAUSE|TAUKO|PAUSE|PAUZA|PAUS|ПАУЗА|ポーズ|일시 정지|暫停",
    "SKIP|PASSER|SALTA|ÜBERSPRINGEN|OMITIR|OVERSLAAN|SALTAR|SPRING OVER|OHITA|HOPP OVER|POMIŃ|HOPPA ÖVER|ПРОПУСТИТЬ|スキップ|건너뛰기|略過",
    "RESUME|REPRENDRE|RIPRENDI|FORTFAHREN|REANUDAR|HERVATTEN|RETOMAR|FORTSÆT|JATKA|FORTSETT|WZNÓW|FORTSÄTT|ПРОДОЛЖИТЬ|再開|계속|繼續",
    "BACK TO THE FILM|RETOUR AU FILM|TORNA AL FILMATO|ZURÜCK ZUM FILM|VOLVER AL VÍDEO|TERUG NAAR DE FILM|VOLTAR AO FILME|TILBAGE TIL FILMEN|TAKAISIN ELOKUVAAN|TILBAKE TIL FILMEN|WRÓĆ DO FILMU|TILLBAKA TILL FILMEN|ВЕРНУТЬСЯ К ФИЛЬМУ|ムービーに戻る|영상으로 돌아가기|返回影片",
    // ---- hints in the game that speak of the wireless controller
    "Hold both {L} & {R} and circle the mouse anti-clockwise {CCW}|Maintenez {L} & {R} et décrivez des cercles avec la souris dans le sens antihoraire {CCW}|Tieni premuti {L} e {R} e muovi il mouse in cerchio in senso antiorario {CCW}|{L} und {R} gedrückt halten und die Maus gegen den Uhrzeigersinn kreisen {CCW}|Mantén pulsados {L} y {R} y mueve el ratón en círculos en sentido antihorario {CCW}|Hou {L} en {R} ingedrukt en draai rondjes met de muis tegen de klok in {CCW}|Mantém premidos {L} & {R} e move o rato em círculos no sentido anti-horário {CCW}|Hold {L} og {R}, og kør musen rundt mod uret {CCW}|Pidä {L} ja {R} painettuina ja pyöritä hiirtä vastapäivään {CCW}|Hold inne {L} og {R}, og beveg musen rundt mot klokken {CCW}|Przytrzymaj {L} i {R} i zataczaj myszą kręgi przeciwnie do ruchu wskazówek zegara {CCW}|Håll ner {L} och {R} och rör musen i cirklar moturs {CCW}|Удерживая {L} и {R}, вращайте мышь против часовой стрелки {CCW}|{L} と {R} をホールドしたままマウスを反時計回りに回す {CCW}|{L}과 {R}을 누른 채 마우스를 시계 반대 방향으로 돌리십시오 {CCW}|按住 {L} 和 {R}，並以逆時針方向繞圈移動滑鼠 {CCW}",
    "{CW} Circle the mouse clockwise|{CW} Décrivez des cercles avec la souris dans le sens horaire|{CW} Muovi il mouse in cerchio in senso orario|{CW} Maus im Uhrzeigersinn kreisen|{CW} Mueve el ratón en círculos en sentido horario|{CW} Draai rondjes met de muis met de klok mee|{CW} Move o rato em círculos no sentido horário|{CW} Kør musen rundt med uret|{CW} Pyöritä hiirtä myötäpäivään|{CW} Beveg musen rundt med klokken|{CW} Zataczaj myszą kręgi zgodnie z ruchem wskazówek zegara|{CW} Rör musen i cirklar medurs|{CW} Вращайте мышь по часовой стрелке|{CW} マウスを時計回りに回す|{CW} 마우스를 시계 방향으로 돌리십시오|{CW} 以順時針方向繞圈移動滑鼠",
    "{CCW} Circle the mouse anti-clockwise|{CCW} Décrivez des cercles avec la souris dans le sens antihoraire|{CCW} Muovi il mouse in cerchio in senso antiorario|{CCW} Maus gegen den Uhrzeigersinn kreisen|{CCW} Mueve el ratón en círculos en sentido antihorario|{CCW} Draai rondjes met de muis tegen de klok in|{CCW} Move o rato em círculos no sentido anti-horário|{CCW} Kør musen rundt mod uret|{CCW} Pyöritä hiirtä vastapäivään|{CCW} Beveg musen rundt mot klokken|{CCW} Zataczaj myszą kręgi przeciwnie do ruchu wskazówek zegara|{CCW} Rör musen i cirklar moturs|{CCW} Вращайте мышь против часовой стрелки|{CCW} マウスを反時計回りに回す|{CCW} 마우스를 시계 반대 방향으로 돌리십시오|{CCW} 以逆時針方向繞圈移動滑鼠",
    "Tilt the mouse|Inclinez la souris|Inclina il mouse|Maus neigen|Inclina el ratón|Kantel de muis|Inclina o rato|Vip musen|Kallista hiirtä|Vipp musen|Porusz myszą|Luta musen|Наклоните мышь|マウスを傾ける|마우스를 기울이십시오.|傾斜滑鼠",
    "Hold both {L} & {R} and turn the left stick anti-clockwise {CCW}|Maintenez {L} & {R} et tournez le stick gauche dans le sens antihoraire {CCW}|Tieni premuti {L} e {R} e ruota la levetta sinistra in senso antiorario {CCW}|{L} und {R} gedrückt halten und den linken Stick gegen den Uhrzeigersinn drehen {CCW}|Mantén pulsados {L} y {R} y gira el stick izquierdo en sentido antihorario {CCW}|Hou {L} en {R} ingedrukt en draai de linkerstick tegen de klok in {CCW}|Mantém premidos {L} & {R} e roda o stick esquerdo no sentido anti-horário {CCW}|Hold {L} og {R}, og drej venstre styrepind mod uret {CCW}|Pidä {L} ja {R} painettuina ja pyöritä vasenta sauvaa vastapäivään {CCW}|Hold inne {L} og {R}, og roter venstre stikke mot klokken {CCW}|Przytrzymaj {L} i {R} i obracaj lewy drążek przeciwnie do ruchu wskazówek zegara {CCW}|Håll ner {L} och {R} och vrid vänster spak moturs {CCW}|Удерживая {L} и {R}, вращайте левый стик против часовой стрелки {CCW}|{L} と {R} をホールドしたまま左スティックを反時計回りに回す {CCW}|{L}과 {R}을 누른 채 왼쪽 스틱을 시계 반대 방향으로 돌리십시오 {CCW}|按住 {L} 和 {R}，並以逆時針方向轉動左類比搖桿 {CCW}",
    "{CW} Turn the left stick clockwise|{CW} Tournez le stick gauche dans le sens horaire|{CW} Ruota la levetta sinistra in senso orario|{CW} Linken Stick im Uhrzeigersinn drehen|{CW} Gira el stick izquierdo en sentido horario|{CW} Draai de linkerstick met de klok mee|{CW} Roda o stick esquerdo no sentido horário|{CW} Drej venstre styrepind med uret|{CW} Pyöritä vasenta sauvaa myötäpäivään|{CW} Roter venstre stikke med klokken|{CW} Obracaj lewy drążek zgodnie z ruchem wskazówek zegara|{CW} Vrid vänster spak medurs|{CW} Вращайте левый стик по часовой стрелке|{CW} 左スティックを時計回りに回す|{CW} 왼쪽 스틱을 시계 방향으로 돌리십시오|{CW} 以順時針方向轉動左類比搖桿",
    "{CCW} Turn the left stick anti-clockwise|{CCW} Tournez le stick gauche dans le sens antihoraire|{CCW} Ruota la levetta sinistra in senso antiorario|{CCW} Linken Stick gegen den Uhrzeigersinn drehen|{CCW} Gira el stick izquierdo en sentido antihorario|{CCW} Draai de linkerstick tegen de klok in|{CCW} Roda o stick esquerdo no sentido anti-horário|{CCW} Drej venstre styrepind mod uret|{CCW} Pyöritä vasenta sauvaa vastapäivään|{CCW} Roter venstre stikke mot klokken|{CCW} Obracaj lewy drążek przeciwnie do ruchu wskazówek zegara|{CCW} Vrid vänster spak moturs|{CCW} Вращайте левый стик против часовой стрелки|{CCW} 左スティックを反時計回りに回す|{CCW} 왼쪽 스틱을 시계 반대 방향으로 돌리십시오|{CCW} 以逆時針方向轉動左類比搖桿",
    "Move the left analog stick|Déplacez le stick analogique gauche|Muovi la levetta analogica sinistra|Linken Analogstick bewegen|Mueve el stick analógico izquierdo|Beweeg de linker analoge stick|Move o stick analógico esquerdo|Bevæg venstre analoge styrepind|Liikuta vasenta analogista sauvaa|Beveg venstre analoge stikke|Porusz lewym drążkiem analogowym|Rör vänster analoga spak|Двигайте левый аналоговый стик|左アナログスティックを動かす|왼쪽 아날로그 스틱을 움직이십시오.|移動左類比搖桿",
    "Hold {L} & {R}|Maintenez {L} & {R}|Tieni premuti {L} e {R}|{L} und {R} gedrückt halten|Mantén pulsados {L} y {R}|Hou {L} en {R} ingedrukt|Mantém premidos {L} & {R}|Hold {L} og {R}|Pidä {L} ja {R} painettuina|Hold inne {L} og {R}|Przytrzymaj {L} i {R}|Håll ner {L} och {R}|Удерживайте {L} и {R}|{L} と {R} をホールド|{L}과 {R}을 누르고 계십시오.|按住 {L} 和 {R}",
    "Hold {R}|Maintenir {R}|Tieni premuto {R}|{R} gedrückt halten|Mantén pulsado {R}|Hou {R} ingedrukt|Mantém premido {R}|Hold {R}|Pidä {R} painettuna|Hold inne {R}|Przytrzymaj {R}|Håll ner {R}|Удерживайте {R}|{R} をホールド|{R}을 누르고 계십시오.|按住 {R}",
    "Hold the mouse steady for increased accuracy|Maintenez la souris immobile pour une meilleure précision|Per incrementare l'accuratezza mantieni fermo il mouse|Halten Sie die Maus für größere Präzision ruhig.|Mantén el ratón quieto para obtener una mayor precisión.|Hou de muis stil om nauwkeuriger te richten|Mantém a mira fixa segurando o rato imóvel|Hold musen i ro for at opnå bedre præcision|Tähtäys on tarkempaa, kun pidät hiiren vakaana.|Hold musen stødig for større nøyaktighet|Aby zwiększyć celność, trzymaj mysz nieruchomo.|Håll musen stilla för bättre precision|Чтобы метко стрелять, держите мышь неподвижно|マウスを動かさずに構えて、命中率を高める。|명중률을 향상시키려면 마우스를 움직이지 마십시오.|穩定握住滑鼠可增加準確度。",
    "Scroll {W} to change zoom mode|Faites défiler {W} pour changer de mode de zoom|Scorri {W} per cambiare la modalità di zoom|{W} drehen, um den Zoom-Modus zu ändern.|Gira {W} para cambiar el modo de zoom.|Scrol met {W} voor een andere zoomstand|Roda {W} para mudares o modo de zoom|Rul med {W} for at skifte zoomtilstand|Vaihda lähennystapaa vierittämällä {W}|Rull med {W} for å endre zoommodus|Przewiń {W}, aby zmienić tryb zbliżenia|Skrolla med {W} för att byta zoomläge|Прокрутите {W}, чтобы изменить режим прицеливания|{W} ズーム|줌 배율을 바꾸려면 {W} 휠을 굴리십시오.|滾動 {W} 可變更縮放模式。",
};

static const std::map<std::string, std::vector<std::string>>& texts() {
    static const auto all = [] { std::map<std::string, std::vector<std::string>> m; for (const char* line : table) { std::vector<std::string> v; const std::string s = line; for (size_t p = 0;;) { const size_t q = s.find('|', p); v.push_back(s.substr(p, q - p)); if (q == s.npos) break; p = q + 1; }
        if (v.size() != LANG_COUNT) kz_log("texts: \"%s\" has %zu languages, not %d", v[0].c_str(), v.size(), (int)LANG_COUNT); else m[v[0]] = v; } return m; }();
    return all;
}
static std::atomic<int> now{ LANG_EN };
int text_lang() { return now; }
static const struct { const char* code, * folder; } names[LANG_COUNT] = { { "en", "English" }, { "fr", "French" }, { "it", "Italian" }, { "de", "German" }, { "es", "Spanish" }, { "nl", "Dutch" }, { "pt", "Portuguese" }, { "da", "Danish" }, { "fi", "Finnish" }, { "no", "Norwegian" }, { "pl", "Polish" }, { "sv", "Swedish" }, { "ru", "Russian" }, { "ja", "Japanese" }, { "ko", "Korean" }, { "zh-hk", "Chinese_Traditional" } };
void text_lang_set(int l) { if (l >= 0 && l < LANG_COUNT && now.exchange(l) != l) kz_log("language: %s", names[l].folder); }
int text_lang_from(const std::string& s) { // LocalCachePS3/Lumps/German/CachedJspMainMenu.core, Interface/SVO/SVML/de/kin/menu/mainmenu.jsp
    size_t to = std::string::npos, from = std::string::npos;
    for (const char* before : { "/lumps/", "/svml/" }) for (size_t i = 0; i + strlen(before) < s.size(); i++) if (!_strnicmp(s.c_str() + i, before, strlen(before))) { from = i + strlen(before); to = s.find('/', from); }
    if (to == std::string::npos) return LANG_EN; const std::string part = s.substr(from, to - from);
    for (int l = 0; l < LANG_COUNT; l++) if (!_stricmp(part.c_str(), names[l].code) || !_stricmp(part.c_str(), names[l].folder)) return l; return LANG_EN; // "en-gb", "zh-cn": unfinished copies the game does not offer
}
const char* tr(const char* english, int lang) {
    if (lang < 0) lang = now; auto& t = texts(); auto i = t.find(english); if (i != t.end()) return i->second[lang].c_str();
    static std::mutex m; static std::set<std::string> said; std::lock_guard g(m); if (said.insert(english).second) kz_log("texts: \"%s\" has no translation", english); return english;
}
#ifdef _WIN32
std::wstring text_wide(const char* s) { const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0); std::wstring w(n > 0 ? n - 1 : 0, L'\0'); if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n); return w; }
std::string text_utf8(const std::wstring& w) { const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr); std::string s(n, '\0'); if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr); return s; }
#else
std::wstring text_wide(const char* s) {
    std::wstring w; if (!s) return w;
    for (const u8* p = (const u8*)s; *p;) {
        u32 cp = *p++;
        if ((cp & 0xE0) == 0xC0 && p[0]) { cp = ((cp & 0x1F) << 6) | (*p++ & 0x3F); }
        else if ((cp & 0xF0) == 0xE0 && p[0] && p[1]) { cp = ((cp & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
        else if ((cp & 0xF8) == 0xF0 && p[0] && p[1] && p[2]) { cp = ((cp & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
        w.push_back((wchar_t)cp);
    }
    return w;
}
std::string text_utf8(const std::wstring& w) {
    std::string s;
    for (wchar_t ch : w) {
        u32 cp = (u32)ch;
        if (cp < 0x80) s.push_back((char)cp);
        else if (cp < 0x800) { s.push_back((char)(0xC0 | (cp >> 6))); s.push_back((char)(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) { s.push_back((char)(0xE0 | (cp >> 12))); s.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); s.push_back((char)(0x80 | (cp & 0x3F))); }
        else { s.push_back((char)(0xF0 | (cp >> 18))); s.push_back((char)(0x80 | ((cp >> 12) & 0x3F))); s.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); s.push_back((char)(0x80 | (cp & 0x3F))); }
    }
    return s;
}
#endif

// ---- hints
// Hints that speak of the wireless controller, said for what is in use: keyboard and mouse (both mouse buttons, then circles), or an Xbox controller (no motion sensors: LB and RB held, then the left stick; input.cpp).
// They are known by their pictures, which are the same in every language: both hands and both arrows, one arrow alone, the right hand alone. Two need their words:
// "Tilt the wireless controller" has no picture, and the Korean and Chinese texts of the charge name the trigger where the others name the right hand.
static const std::wstring tilt[LANG_COUNT] = { L"Tilt the wireless controller", L"Inclinez la manette sans fil", L"Inclina il controller wireless", L"Wireless-Controller neigen", L"Inclina el mando inal\u00E1mbrico", L"Kantel de draadloze controller", L"Inclina o Comando sem fios", L"Vip den tr\u00E5dl\u00F8se controller", L"Kallista langatonta ohjainta",
    L"Vipp den tr\u00E5dl\u00F8se h\u00E5ndkontrollen", L"Porusz kontrolerem bezprzewodowym", L"Luta den tr\u00E5dl\u00F6sa handkontrollen", L"\u041D\u0430\u043A\u043B\u043E\u043D\u0438\u0442\u0435 \u0431\u0435\u0441\u043F\u0440\u043E\u0432\u043E\u0434\u043D\u043E\u0439 \u043A\u043E\u043D\u0442\u0440\u043E\u043B\u043B\u0435\u0440",
    L"\u30EF\u30A4\u30E4\u30EC\u30B9\u30B3\u30F3\u30C8\u30ED\u30FC\u30E9\uFF08SIXAXIS\uFF09\u3092\u50BE\u3051\u308B", L"\uBB34\uC120 \uCEE8\uD2B8\uB864\uB7EC\uB97C \uAE30\uC6B8\uC774\uC2ED\uC2DC\uC624.", L"\u50BE\u659CSIXAXIS\x0099\u7121\u7DDA\u63A7\u5236\u5668" };
static const std::wstring steady[] = { L"Hold the wireless controller steady for increased accuracy", L"Maintenez la manette sans fil fermement pour une meilleure pr\u00E9cision", L"Per incrementare l'accuratezza mantieni ben saldo il controller wireless", L"Halten Sie den Wireless-Controller f\u00FCr gr\u00F6\u00DFere Pr\u00E4zision ruhig.", L"Sost\u00E9n el mando inal\u00E1mbrico con firmeza para obtener una mayor precisi\u00F3n.", L"Hou de draadloze controller recht om nauwkeuriger te richten", L"Mant\u00E9m a mira fixa nivelando o comando sem fios", L"Hold den tr\u00E5dl\u00F8se controller i ro for at opn\u00E5 bedre pr\u00E6cision", L"Ampuminen on tarkempaa, kun pid\u00E4t langatonta ohjainta vakaana.", L"T\u00E4ht\u00E4ys on tarkempaa, kun pid\u00E4t langatonta ohjainta vakaana.", L"Hold den tr\u00E5dl\u00F8se h\u00E5ndkontrollen st\u00F8dig for st\u00F8rre n\u00F8yaktighet", L"Aby zwiekszy\u0107 celno\u015B\u0107, trzymaj stabilnie sw\u00F3j kontroler bezprzewodowy.", L"H\u00E5ll den tr\u00E5dl\u00F6sa handkontrollen stadigt f\u00F6r b\u00E4ttre precision", L"\u0427\u0442\u043E\u0431\u044B \u043C\u0435\u0442\u043A\u043E \u0441\u0442\u0440\u0435\u043B\u044F\u0442\u044C, \u0434\u0435\u0440\u0436\u0438\u0442\u0435 \u0431\u0435\u0441\u043F\u0440\u043E\u0432\u043E\u0434\u043D\u043E\u0439 \u043A\u043E\u043D\u0442\u0440\u043E\u043B\u043B\u0435\u0440 \u043A\u0430\u043A \u043C\u043E\u0436\u043D\u043E \u0440\u043E\u0432\u043D\u0435\u0435", L"\u30EF\u30A4\u30E4\u30EC\u30B9\u30B3\u30F3\u30C8\u30ED\u30FC\u30E9\uFF08SIXAXIS\uFF09\u3092\u56FA\u5B9A\u3057\u3066\u3001\u547D\u4E2D\u7387\u3092\u9AD8\u3081\u308B\u3002", L"\uBA85\uC911\uB960\uC744 \uD5A5\uC0C1\uC2DC\uD0A4\uB824\uBA74 \uBB34\uC120 \uCEE8\uD2B8\uB864\uB7EC\uB97C \uC548\uC815\uC801\uC73C\uB85C \uC7A1\uC73C\uC2ED\uC2DC\uC624.", L"\uBA85\uC911\uB960\uC744 \uD5A5\uC0C1\uC2DC\uD0A4\uB824\uBA74 \uBB34\uC120 \uCEE8\uD2B8\uB864\uB7EC\uB97C \uC548\uC815\uB418\uAC8C \uC7A1\uC73C\uC2ED\uC2DC\uC624.", L"\u7A69\u5B9A\u63E1\u7DCA\u7121\u7DDA\u63A7\u5236\u5668\u53EF\u589E\u52A0\u6E96\u78BA\u5EA6\u3002" };
static const std::wstring trigger = L"[ICON group=gamefunction id=PrimaryFire]", hold[2] = { trigger + L"\uC744 \uB204\uB974\uACE0 \uACC4\uC2ED\uC2DC\uC624.", L"\u6309\u4F4F " + trigger };
const char* hint_for(const std::wstring& t, bool keyboard, bool wheel) { // wheel: the sniper's zoom is on the mouse wheel
    auto has = [&](const wchar_t* w) { return t.find(w) != t.npos; }; const bool left = has(L"id=GrabLeftHand]"), right = has(L"id=GrabRightHand]"), cw = has(L"[ICON group=default id=1]"), ccw = has(L"[ICON group=default id=2]"); size_t pictures = 0; for (size_t i = 0; (i = t.find(L"[ICON ", i)) != t.npos; i++) pictures++;
    const char* now = nullptr;
    if (left && right && cw && ccw) now = keyboard ? "Hold both {L} & {R} and circle the mouse anti-clockwise {CCW}" : "Hold both {L} & {R} and turn the left stick anti-clockwise {CCW}";
    else if (pictures == 1 && cw) now = keyboard ? "{CW} Circle the mouse clockwise" : "{CW} Turn the left stick clockwise"; else if (pictures == 1 && ccw) now = keyboard ? "{CCW} Circle the mouse anti-clockwise" : "{CCW} Turn the left stick anti-clockwise";
    else if (!pictures) { for (auto& w : tilt) if (t == w) now = keyboard ? "Tilt the mouse" : "Move the left analog stick"; }                    // arming a charge (Blood Meridian)
    else if (pictures == 1 && (right || t == hold[0] || t == hold[1])) now = !keyboard ? "Hold {L} & {R}" : "Hold {R}";                         // a charge: the console needs R1 alone, the Xbox controller both; the mouse the right button
    else if (pictures == 1 && keyboard && wheel && has(L"id=ZoomModeSwitch]")) now = "Scroll {W} to change zoom mode";                    // the sniper's zoom: the console steps through with a button, the mouse rolls the wheel
    if (!pictures && keyboard) for (auto& w : steady) if (t == w) now = "Hold the mouse steady for increased accuracy";                    // the sniper rifle (Salamun Bridge, Visari Square)
    return now;
}
std::wstring hint_text(const char* english, int lang) {
    std::string say = tr(english, lang);
    for (auto& [mark, icon] : { std::pair<const char*, const char*>{ "{L}", "[ICON group=gamefunction id=GrabLeftHand]" }, { "{R}", "[ICON group=gamefunction id=GrabRightHand]" }, { "{CW}", "[ICON group=default id=1]" }, { "{CCW}", "[ICON group=default id=2]" }, { "{W}", "[ICON group=gamefunction id=ZoomModeSwitch]" } }) if (size_t i = say.find(mark); i != say.npos) say.replace(i, strlen(mark), icon);
    return text_wide(say.c_str());
}
int text_check() { // tests: every line of the table complete, every mark where the English has it; the number of faults
    int bad = 0; for (const char* line : table) { std::vector<std::string> v; const std::string l = line; for (size_t p = 0;;) { const size_t q = l.find('|', p); v.push_back(l.substr(p, q - p)); if (q == l.npos) break; p = q + 1; }
        if (v.size() != LANG_COUNT) { printf("%zu languages: %s\n", v.size(), v[0].c_str()); bad++; continue; }
        for (auto& x : v) { if (x.empty() || x.front() == ' ' || x.back() == ' ' || x.find_first_of("\"\\<>") != x.npos) { printf("\"%s\" in %s\n", x.c_str(), v[0].c_str()); bad++; } for (const char* m : { "{L}", "{R}", "{CW}", "{CCW}", "{W}" }) if ((x.find(m) == x.npos) != (v[0].find(m) == v[0].npos)) { printf("%s of %s: %s\n", m, v[0].c_str(), x.c_str()); bad++; } } }
    return bad;
}
