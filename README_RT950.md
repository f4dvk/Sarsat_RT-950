# Sarsat RT-950 — firmware du RD-55 sur le Radtel RT-950 Pro

Ce dépôt porte le firmware Sarsat du **Baofeng RD-55 Pro** (mêmes menus, mêmes
décodeurs) sur le **Radtel RT-950 Pro**, avec ses **trois VFO** et un affichage
redessiné à la résolution de sa dalle. Il suit le dépôt Sarsat_RD-55 (remote
`rd55`) : les évolutions du RD-55 se récupèrent par `git pull rd55 master`.

> **Poste neuf** : le firmware fait passer la puce en mode 224 Ko de RAM à son
> premier démarrage, puis redémarre de lui-même (validé sur un poste d'usine
> le 5 décembre 2026).

## Matériel

| Élément | RT-950 Pro | Source |
|---|---|---|
| Processeur | Artery AT32F403A, Cortex-M4F, 1 Mo de flash, 96 Ko de RAM (224 Ko par l'octet d'option EOPB0) | firmware d'usine, nicAI950, Hertzz58 |
| Horloge | quartz 8 MHz × 15 = 120 MHz, comme l'usine (240 MHz plante) | V0.27 0x0801FA90 |
| Radio | 2 × BK4829 (registres du BK4819) : A = VHF (< 280 MHz), B = UHF et HF (< 70 MHz, relais PC4) | nicAI950 `radio.c` |
| Récepteur HF | SI4732 (I²C logiciel PB6/PB7, adresse 0x11, reset PA6 ; entrée PA7/PC5 : FM 0/0, AM-BLU 1/1) ; son audio passe par l'ampli partagé (PB8 et PE4 hauts, PE1 bas) et arrive sur PA2 | V0.27, notes de FerriteFW, mesuré |
| Trajets RF | actifs à l'état **haut**, un seul à la fois | V0.27 0x0801CE68 |
| Audio reçu → MCU | PA2 : les sorties BF des **deux** puces y arrivent additionnées | mesuré |
| Audio MCU → modulateur | DAC 1 (PA4), PC12 haut ; entre par l'entrée micro de la puce | nicAI950 |
| Puissance d'émission | DAC 2 (PA5), valeur d'étalonnage d'usine sur 8 bits (flash externe 0xF000) | V0.27 0x0801E2E0 |
| Micro | va directement au BK4829 : **non lu par le MCU** (pas de C4FM/YSF en émission) | V0.27 |
| Écran | ST7789V 240 × 320 portrait, 65 536 couleurs, bus 8080 sur PD0..PD15 | V0.27, Hertzz58 |
| Flash externe | 4 Mo SPI (PB12..PB15) | lu sur le poste |
| GPS | USART3, 9600 bauds, PA8 bas = marche | V0.27 |
| Bluetooth | module BLE « walkie-talkie » sur USART1, **9600 bauds**, alimentation **PB9 haut** | V0.27 0x0801F670, mesuré |
| Câble de programmation | UART4 (PC10/PC11), 115200 bauds : console et mise à jour | V0.27 |

## Affichage

À la résolution de la dalle : écran principal à trois VFO (S-mètre, niveau en
dBm, spectre audio sur le VFO en service), menus à tuiles, fiche de station
APRS avec boussole, écran SARSAT, écrans des décodeurs (APRS, POCSAG, sondes,
ISM, Marine, ACARS) et historique, écran de démarrage. L'image SSTV reste en
160 × 128 agrandie à 240 × 192 (65 536 couleurs), entourée de son état. Les
sous-menus de réglage sont ceux du RD-55, agrandis 1,5 fois.

Depuis le 30 décembre 2026, l'image à émettre (SSTV → View) et l'image reçue
revue dans Histo sont tracées **directement en 240 × 192**, ligne par ligne,
au lieu de passer par l'image 160 × 128 agrandie : plus nettes, et plus vite
affichées grâce à la lecture rapide de la flash externe (voir « Mémoire »).

S-mètre de l'écran principal : la **lecture en points S** est au bout du
barre-graphe (S1 à S9, puis +10 à +60), le niveau en dBm reste à sa place.

Barre d'état : le pavé « VFO A » a disparu (16 décembre 2026) — la lettre du
VFO est déjà sur la plaque de chaque bloc. À sa place, de gauche à droite :
le **GPS** (épingle verte avec le nombre de satellites quand le point est
fait, grise pendant la recherche, rien quand le GPS est éteint), le symbole
**Bluetooth** (cyan quand l'appli dialogue, gris quand le module est seulement
allumé) et, quand la balise APRS est réglée sur un intervalle, une flèche et
le **décompte avant la prochaine trame** (`m:ss`, ambre, magenta dans les dix
dernières secondes). En SmartBeaconing, la vitesse du GPS ne compte qu'après
8 s de suite au-dessus de la vitesse basse du profil (un GPS immobile
annonce quelques km/h de temps en temps : la balise partait à l'arrêt), et
le décompte suit la règle : cadence
de la vitesse mesurée, recalculée à chaque passage, et il tombe d'un coup
dès que le cap a assez tourné (corner pegging, au plus tard à la fin du
temps minimum entre deux balises de virage) ; sans point GPS, c'est la
cadence lente. Le décompte est aussi en bas de l'écran 160 × 128 (`BCN m:ss`).

Le bus de l'écran est lent (8080 piloté bit à bit) : depuis le 6 décembre, les
tracés d'un écran sont d'abord notés puis composés par bandes de 16 lignes, et
chaque pixel n'est envoyé qu'une fois, dans sa couleur finale. Plus de
clignotement quand un écran se redessine (fond effacé puis texte).

## Ce qui fonctionne (6 décembre 2026)

Essayé sur le poste : démarrage, écran, clavier et molette, réception FM/AM,
décodage APRS, VFO APRS et triple veille (menu Modes → AprsVFO), réception SSTV,
récepteur HF SI4732 (AM, BLU, FM ; signaux FT8 entendus sur 14,074 MHz),
émission (porteuse, puissance d'étalonnage), Bluetooth avec l'appli (connexion,
état, envoi de photo), mise à jour par le câble.

Puissance mesurée en H : 6,7 W au plus en UHF, même avec la commande du PA
au maximum (255) ; activer en plus la sortie PA-CTL de la BK4829 (registre
0x36, toutes polarisations essayées le 8 décembre) ne change rien : la limite
est l'étage final, pas le firmware.

Fait mais **pas encore validé sur l'air** : décodeurs FT8, FT4, SSTV, CW,
RTTY et APRS 300 Bd de l'écran HF (validés au banc) ; décodage SARSAT, sondes, POCSAG,
ISM, Marine, ACARS (réglages radio alignés sur le firmware f4hwn v6 de
l'UV-K1) ; niveau des trames APRS émises ; émission SSTV ; correction du niveau
en dBm par bande (Service → DbmCal).

AM et ACARS (6 décembre 2026) : réglages alignés sur le firmware f4hwn du
BK4829 (AM d'un VFO sur la sortie AF 1, démodulateur commuté par le bit 0 du
registre 0x31 ; AF 7 pour l'ACARS ; registres 0x2B, 0x2F, 0x54, 0x55 du profil
AM, porte de bruit coupée). ACARS décodé au banc sur 434,2 MHz, de −101 à
−77 dBm ; pas encore essayé sur une vraie fréquence ACARS.

Décodeurs, 6 décembre 2026 (essais au LibreSDR sur 434,2 MHz, outils
`tools/*_libresdr.py`) :

- **ISM** : la puce passe en AM (AF 7, filtre FI large, CAG figée, comme le
  dépôt temp433 et le firmware f4hwn) et le décodeur suit l'enveloppe (liste
  des fronts, seuil sur le pic) : télécommandes et capteurs décodés de −51 à
  −86 dBm, là où la FSK du discriminateur ne donnait rien sur ce poste ;
- **POCSAG** : réglage « HT » relevé dans un firmware Radtel modifié (AF 1,
  filtre FI 0x3028, 0x2B = 0x0700) et correcteur à un étage (300 Hz, arrêté
  sous 40 Hz) : 7 messages sur 9 contre 2 sur 9 vers −91 dBm ; messages
  numériques vérifiés ;
- **sondes** : cap et distance depuis le poste sur la fiche, avec la
  boussole (GPS synchronisé), comme l'APRS, l'ACARS et le SARSAT ;
- **décodeur gardé sur un VFO** : le niveau en dBm de la fiche est celui de
  sa fréquence (jusqu'au 31/12/2026 c'était celui de la fréquence APRS
  surveillée à côté) ;
- **sondes M10 / M20** : corrélateur d'en-tête normalisé, écrêtage de la
  capture, essai des bits les moins sûrs contre la somme de contrôle
  (« n bit(s) corrected » sur la fiche), et plus de relance de la capture
  sur un faux pic au milieu d'une trame : au banc simulé, 30 trames sur 30
  jusqu'à 1 dB de rapport signal / bruit (3 sur 30 à 3 dB avant) ;
- **SARSAT** : moteur de détection corrigé (le continu partait de 2048 au lieu
  du niveau de repos 1208 : le plancher de bruit était faux et la première
  salve bloquait la suite) et **second décodeur** synchrone au bit, essayé sur
  toute la fenêtre quand le découpeur échoue ; décodé à −119 dBm (essai de
  l'utilisateur). Son travail est dans son propre tampon, pas sur la pile
  du fil radio, et sans division 64 bits par échantillon. Si la mémoire manque pour le second décodeur, l'écran le dit
  en rouge (« 2e decodeur saute : memoire ») ;
- **AIS** : une trame refusée par le CRC est reprise en retournant les
  décisions les moins sûres du découpeur (une, ou deux sur les comptes rendus
  de position), acceptée seulement si le CRC et la longueur du type
  concordent, et marquée « n bit(s) corrected ». Au banc (960 salves par
  point) : 397 → 573 salves décodées à 8 dB de rapport signal / bruit, aucune
  fausse trame ; sur le poste : 20/20 jusqu'au seuil FM, et à ce seuil 17/20
  dont 5 corrigées ;
- chaque fiche de trame décodée porte le niveau reçu (« recu −87 dBm »).

**Télémétrie APRS** (11-12 décembre 2026) : trames `T#` et télémétrie base91
des positions, et les définitions envoyées par message par la station
(`PARM.` noms, `UNIT.` unités, `EQNS.` coefficients a·x²+b·x+c, `BITS.` sens
des bits et titre du projet, APRS101 ch. 13). Les définitions sont gardées
pour les 4 dernières stations ; une trame s'affiche alors en clair
(« #42 Station meteo », « Vbat=12.55V Temp=21.5C », « on: Porte=ouv ») au
lieu de valeurs brutes. Ligne « TLM … kept » quand une définition arrive.

**Niveau en dBm en UHF** (11 décembre 2026) : l'entrée UHF n'a pas le même
gain partout. Mesure de l'utilisateur au générateur à −110 dBm : −110 lu à
434,2 MHz, −106 à 401 MHz. Correction interpolée entre ces points (table
`rssiUhf[]` de `radio_RT950.c`), sur le VFO en service, l'autre puce et le
niveau APRS ; Service → DbmCal s'ajoute par-dessus. VHF et HF : pas mesurés.

### Récepteur HF (SI4732)

Menu Modes → **HF**. AM, LSB, USB de 150 kHz à 30 MHz, FM radiodiffusion
de 64 à 108 MHz. Écran : pastilles mode / bande / filtre, fréquence (dizaines
de Hz en BLU), S-mètre (S9 = 34 dBµV), niveau, SNR, puis le spectre audio de
0 à 4 kHz et sa cascade. Le SI4732 a son propre fil d'exécution
(`si4732_RT950.c`, `si4732_request()`) : la mise sous tension (0,5 s) et le
chargement du patch BLU (2 à 3,5 s ; abandonné si la bande demandée n'est
plus en BLU) ne bloquent rien. Les deux BK4829 restent en réception, muettes,
sans la veille (elle reprend en sortant) ; **l'émission est coupée** tant que l'écran est ouvert
(l'antenne est sur l'entrée du SI4732).

| Touche | Effet |
|---|---|
| molette, ↑ / ↓ | fréquence, d'un pas |
| ← / → | pas plus fin / plus gros (AM 1-10 kHz, BLU 10 Hz-5 kHz, FM 10-100 kHz) |
| MENU | fenêtre **MENU** : Mode, Filtre, Décodeur, CAG / gain, Bande (voir « Fenêtres de choix ») |
| 1 | fenêtre des modes : AM, LSB, USB, FM |
| 2 | fenêtre des filtres (AM 6 à 1 kHz, BLU 0,5 à 4 kHz ; rien en FM) |
| 4 / 6 | bande précédente / suivante (20 bandes radiodiffusion et amateur ; les bandes amateur démarrent sur la fréquence FT8). Un passage AM / BLU / FM ne redémarre le SI4732 qu'après 0,7 s sans appui : on fait défiler les bandes sans charger le patch BLU à chacune |
| 7 / 9 | volume du SI4732 |
| 8 | recherche de station en AM / FM (maintenu : vers le bas) |
| # | fréquence en kHz, MENU ou # pour valider |
| 3 | fenêtre des décodeurs : aucun, FT8, FT4, SSTV, CW, RTTY, APRS. Depuis la fréquence FT8 d'une bande, FT4 passe sur la fréquence FT4 (14,080 MHz, 7,0475 MHz...) et inversement |
| 0 | FT8, FT4 : horloge calée sur :00 / :15 / :30 / :45 ; CW : nouvel accrochage ; RTTY : marque et espace inversés ; APRS : texte effacé |
| EXIT | sortie |

La fréquence et le mode de chaque bande, la fréquence, le mode, les pas,
les filtres et les volumes en cours sont gardés à l'arrêt (enregistrement
de l'EEPROM émulée, `core/hfmem.h`).

**Fenêtres de choix** (31 décembre 2026) : mode, filtre, décodeur, gain et
bande ne se font plus défiler, ils se choisissent dans une fenêtre au centre
de l'écran. Haut / bas déplace le curseur (il part du choix en cours), MENU
valide ; le chiffre d'une ligne la prend tout de suite ; EXIT referme sans
rien changer, comme 8 s sans touche. Les 20 bandes tiennent sur trois pages
de huit lignes (« BANDE 1/3 »). Le reste de l'écran est figé pendant que la
fenêtre est ouverte, la réception continue.

**CAG et gain manuel** (MENU → ligne 4) : « Auto » laisse faire le circuit ;
« Gain 7 » à « Gain 1 » coupent son CAG. En AM et en FM le niveau fixe le
gain d'entrée (indice de `AM_AGC_OVERRIDE` / `FM_AGC_OVERRIDE`, du plus fort
au plus faible). En BLU le circuit ignore cet indice : le niveau borne à la
place le gain du volume automatique (propriété 0x3103, de 90 à 12 dB), ce qui
fait redescendre le souffle entre les signaux. La ligne d'état affiche
« gain manuel N/7 ». Ce réglage n'est pas gardé à l'arrêt du poste.

**RDS** en FM : le nom de la station (8 caractères, chacun reçu deux fois à
l'identique avant d'être affiché) remplace « SI4732 » en haut à droite, et
son texte passe sur la ligne d'état, défilant au-delà de 36 caractères. Les
lettres accentuées sont affichées sans accent. C'est le décodeur RDS du
circuit (`FM_RDS_STATUS`), lu toutes les 80 ms par son fil.

**Accord fin en BLU** : sous le kilohertz, la fréquence est rattrapée par le
BFO du circuit, dont un décalage positif **abaisse** la fréquence reçue
(`HF_BFO_SIGN` −1 depuis le 31 décembre 2026 ; avec +1 les petits pas
partaient à l'envers et chaque passage de kilohertz sautait de près de
2 kHz).

**BLU** : le SI4732 a besoin d'un patch de Silicon Labs, qui n'est **ni dans
ce dépôt ni dans le firmware publié** (sans lui, LSB / USB l'affichent et AM
/ FM marchent). Il vient de **votre** firmware d'usine Radtel (V0.18 à V0.30,
vérifié par son SHA-256), et le poste le garde dans sa flash SPI
(0x072000-0x075FFF), que les mises à jour ne touchent pas : à installer
**une seule fois**, les firmwares publiés s'en servent ensuite. Deux façons :

- **par l'appli Android**, onglet **Écran** → « Installer depuis le firmware
  d'origine… », en choisissant le `.BTF` d'usine (Bluetooth du poste sur ON).
  L'appli y cherche le patch et l'envoie au poste (format `S` du transfert
  BEGIN / DATA / END, `btlink_RD55.h`) ; la carte montre ensuite s'il est
  installé (état du POLL) ;
- **par le câble** : `tools/rt950_ssb.py` ajoute le patch à la fin de l'image
  et fabrique un .BTF pour votre poste, à ne pas partager ; au démarrage, ce
  firmware recopie le patch dans la flash SPI.

```
python3 tools/rt950_ssb.py RT_950Pro_V0.27_260203.BTF release/sarsat_rt950.bin release/sarsat_rt950_ssb.BTF
```

La zone n'est prise que si elle est vierge (que des 0x00 / 0xFF) ou déjà à
ce firmware (en-tête `SSB1`) ; le patch y est relu en entier (forme des
lignes, CRC, somme) avant d'être utilisé. C'est la méthode de Ferrite, qui ne
publie pas non plus le patch.

Décodeurs de l'écran HF (même audio, entrée PA2) :

- **FT8** (`dec_ft8.c`) : une ligne de cascade par demi-symbole (1024 points
  à 6,4 kHz, cases de 6,25 Hz), 200 à 2950 Hz, niveaux sur 4 bits (38,7 Ko de
  l'arène des décodeurs), recherche des Costas, LDPC en min-sum, tables, CRC
  et texte de [ft8_lib](https://github.com/kgoba/ft8_lib) (MIT,
  `lib/ft8_lib`). L'heure vient du GPS (même sans position, dès qu'un
  satellite donne l'heure) ou de la touche 0, puis suit le décalage médian des
  messages. Au banc : 178 messages sur les 362 de WSJT-X (22
  enregistrements de ft8_lib), à peu près tout au-dessus de -15 dB ; pas de
  soustraction des signaux ni de seconde passe.
- **FT4** (`dec_ft4.c` : `dec_ft8.c` compilé une seconde fois) : créneaux de
  7,5 s, 4 tonalités espacées de 20,8 Hz, émission attendue 0,3 s après le
  début du créneau (comme WSJT-X). Audio pris à 10,67 kHz (32000/3), une
  ligne de cascade toutes les 24 ms en demi-cases de 10,4 Hz (36,4 Ko), la
  grille commence 0,2 s avant le créneau. Même horloge, mêmes messages,
  même carte que le FT8. Au banc (signaux de synthèse, 6 par créneau) :
  99 % à -5 dB, 97 % à -10 dB, 73 % à -12 dB, 25 % à -14 dB.
- **SSTV** : le décodeur du mode SSTV, l'image agrandie à la place de la
  cascade.
- **CW** (`dec_cw.c`) : accroche la porteuse la plus forte de 300 à
  1500 Hz, vitesse suivie ; au banc, complet à 5 dB de rapport signal / bruit
  dans 500 Hz.
- **RTTY** (`dec_rtty.c`) : 45,45 Bd, 170 Hz, paire de tonalités trouvée
  dans le spectre, marque haute en USB, basse en LSB ; Baudot avec retour
  aux lettres après un espace ; au banc, propre à 3 dB.
- **APRS 300 Bd** (`dec_hfaprs.c`) : AFSK 1600 / 1800 Hz (10,1476 MHz LSB
  en Europe), sept démodulateurs espacés de 45 Hz (±135 Hz autour de
  1700 Hz : une station BLU est rarement calée au hertz), filtre adapté sur
  un bit, PLL de bit de Dire Wolf, NRZI, HDLC, FCS. Une trame doit avoir
  l'allure d'une trame APRS (en-tête d'indicatifs, champ en ASCII 7 bits) et
  finir sur un vrai drapeau. Les trames vont au journal APRS, aux stations,
  au trafic et à la carte de l'appli comme celles du VHF (« via HF ») — jamais
  au digipeater, au TNC KISS ni aux accusés de réception (ils partiraient en
  VHF) — et en texte sous la cascade. Au banc (SNR dans 2500 Hz, désaccord
  jusqu'à ±160 Hz) : 21 % des trames à +2 dB, 93 % à +4 dB, 99 % à +5 dB ; aucune fausse trame sur
  6000 trames bruitées ni sur 13 minutes de bruit seul.

Bancs hôte : `tests/decoders/hf`.

Dans l'appli, onglet **HF** : la fréquence et le mode du récepteur, le
décodeur choisi sur le poste, les messages FT8 / FT4 (heure UTC du créneau,
SNR, dt, fréquence audio, texte ; CQ en vert, locator en bleu) et le texte
CW / RTTY / APRS. Les locators FT8 (« CQ F4DVK JN18 », « F4ABC F4DVK JN18 ») vont sur la
**carte** : un losange au centre du carré (1° sur 2°), vert / ambre / rouge
selon le SNR, avec sa fiche ; « FT8 » en haut à droite les masque. Le
décodage reste dans le poste ; l'appli tire messages et texte par HFREAD
(`btlink_RD55.h`), là où elle en est, chaque seconde tant que l'écran HF du
poste est ouvert. Le mode HF se choisit sur le poste, pas depuis l'appli.

### Satellites (Modes → Satellites)

Suivi des satellites amateurs avec correction de l'effet Doppler
(`ui_sat.c`, calcul d'orbite `core/satorbit.c`, table `core/sattable.c`).

- **Les données viennent de l'appli**, onglet **Satellites** : éléments
  képlériens de CelesTrak (groupe « amateur ») et de l'AMSAT
  (`nasabare.txt`), réunis — le jeu le plus récent de chaque satellite, l'un
  suffit quand l'autre est en panne — et retéléchargés toutes les 12 h, et
  fréquences de la base SatNOGS (chaque semaine), téléchargés d'office. On y coche les satellites qui vont au poste (64 au plus ; les
  relais FM et digipeaters APRS sont cochés d'office) et on modifie leurs
  fréquences (4 par satellite : descente, montée, CTCSS, mode, 12,5 kHz) ;
  ces choix passent avant SatNOGS. La table part par Bluetooth (format
  BEGIN `K`), toute seule à la connexion quand celle du poste n'est pas la
  dernière (interrupteur « Mettre le poste à jour tout seul »), et le poste
  la garde dans sa flash SPI (0x076000-0x079FFF), vérifiée par sa somme de
  contrôle avant d'être prise.
- **Heure et position** : celles du GPS ; sans GPS, l'heure du téléphone
  (envoyée à chaque connexion de l'appli) et la position Lat / Lon du menu
  APRS.
- **La liste** : chaque satellite avec son prochain passage, ceux en vue
  d'abord (« EN VUE »), puis par heure de lever (compte à rebours dans
  l'heure qui vient, heure locale du réglage Fuseau sinon), avec l'élévation
  la plus haute du passage. Haut / Bas choisit, MENU suit, EXIT sort. Le
  curseur reste sur la première ligne (le prochain satellite en vue) tant
  qu'on ne l'a pas déplacé.
- **Calcul des passages** (30 décembre 2026) : 55 ms par tour de l'interface
  (12 ms pendant 0,8 s après une touche et pendant un suivi), les lignes
  affichées d'abord. Sous l'horizon, le pas vient de l'angle au centre de la
  Terre entre le poste et le satellite, qui ne peut pas se refermer plus vite
  que le satellite ne tourne : mêmes passages qu'avant à 2 s près, avec trois
  fois moins de positions calculées (banc PC, 1 393 passages). En vue, pas de
  30 s, lever et coucher à 2 s. Mesuré sur le poste : 56 s pour 25 satellites
  au lieu de 73 s. Les passages trouvés sont gardés quand on quitte l'écran
  et reviennent à la réouverture (même table, poste à moins de 2 km), pas
  après une extinction.
- **Un satellite** : son passage sur le ciel (nord en haut, horizon au bord,
  zénith au centre, vert au lever, rouge au coucher, le satellite en orange),
  azimut, élévation et distance, et le poste le suit : réception sur la
  descente corrigée du Doppler, émission (PTT) sur la montée corrigée pour
  que le satellite l'entende sur sa fréquence, avec son CTCSS. Les
  fréquences bougent par pas de 250 Hz, seule la puce est réaccordée, jamais
  pendant une émission ; pas de veille double pendant le suivi ; le décodeur
  APRS tourne sur un digipeater (ISS 145,825). Haut / Bas : autre fréquence
  du satellite ; gauche / droite : correction de la réception par 250 Hz,
  0 la remet à zéro ; 1 : Doppler coupé / remis ; EXIT : la liste, le canal
  d'avant revient (c'est lui que la sauvegarde garde pendant le suivi).
- **Le niveau**, autrement que sur l'écran VFO : une colonne de 22 segments
  à droite du ciel (échelle et couleurs du S-mètre, S1 à S9+40, lecture en S
  au-dessus, dBm dessous). Squelch fermé, le bruit en gris : un satellite
  encore sous le squelch se voit monter ; ouvert, en couleur, avec la crête
  des 2 dernières secondes en blanc. Sur le ciel, les points du passage où
  le satellite a été entendu, dans la couleur de leur niveau (64 points,
  toutes les 3 s puis moins souvent sur un long passage) ; ils repartent à
  zéro au passage suivant ou sur une autre fréquence du satellite.
- **En émission**, ici comme sur l'écran VFO, la colonne (le S-mètre) montre
  la commande du PA (tension APC de l'étalonnage d'usine pour la fréquence
  et le niveau, réglage fin compris ; pleine à 255) et « PWR H / M / L » :
  le poste n'a pas de mesure de puissance de sortie.
- **Calcul** : SGP4 en double précision (orbites basses, période sous
  225 min ; les orbites hautes sont marquées « haute »), passages cherchés
  quelques positions à la fois pour que l'écran garde son rythme. Au banc
  sur les 94 satellites de CelesTrak : positions à 1 mm de la bibliothèque
  `sgp4` de référence (3 m avec les éléments en simple précision de la
  table), azimut et élévation à 0,001°, vitesse radiale à 0,02 m/s (moins
  de 0,1 Hz de Doppler à 437 MHz) et passages à 0,3 s de Skyfield.
- **LED** : verte squelch ouvert, rouge en émission, comme sur l'écran VFO.
- **Mémoire** : le calcul d'orbite et le dessin du ciel tournent en RAM, mais
  seulement pendant que l'écran est ouvert (zone partagée avec les
  décodeurs, voir « Mémoire ») ; un décodeur en cours est arrêté à
  l'ouverture (le poste passe en FM, le mode revient à la sortie), l'écran
  affiche « Satellites... » le temps qu'il s'arrête.
- Limites : FM seulement (pas de transpondeur linéaire en BLU), à
  l'alternat (le poste n'écoute pas la descente pendant qu'il émet).
  Émission vérifiée par l'utilisateur le 7 décembre 2026.

### Entrée audio du microcontrôleur

Mesuré sur le poste : l'audio des puces radio arrive au microcontrôleur (PA2)
avec un niveau de repos de 1208 points (pas le milieu d'échelle), plafonne
vers 3100, et passe par un **filtre passe-haut de la carte** : sur la sortie
AF 1, deux passe-haut du premier ordre vers 365 Hz (−3 dB vers 500 Hz) ; un
bit n'arrive pas en palier mais en impulsion à chaque transition. Ce filtre
est passif, sur la carte : le firmware d'usine n'a pas d'autre entrée audio
(PA2 seule) et rien ne permet de le contourner. Le firmware en tient compte :

- seuils d'alerte et d'écrêtage des écrans de niveau calés sur ces valeurs ;
- POCSAG : correcteur à un étage (300 Hz, arrêté sous 40 Hz) pour le 1200 et
  le 2400 Bd et le FLEX, audio brut pour le 512 Bd (`dec_pocsag.c`) ;
- le correcteur général à deux étages de `OpMode_Decoder.cpp` (sondes, ISM en
  FSK, Marine) est **coupé par défaut** : la sortie brute du discriminateur
  (AF 9) n'a pas la même réponse que AF 1, et avec lui l'AIS ne décodait plus
  rien sur le poste (29 trames sur 30 sans). Commandes console `F0` / `F1`
  pour l'essayer. SARSAT n'en reçoit jamais : le souffle relevé atteignait
  les butées et les salves étaient rejetées comme écrêtées ;
- ces corrections sont propres au RT-950 : les autres postes n'ont pas ce
  filtre ;
- deux réglages « Gain dec » : sortie filtrée de la puce (SARSAT, APRS, SSTV,
  ACARS) et sortie discriminateur brute (POCSAG, sondes, ISM, Marine). Vue
  niveau du décodeur (touche 5), haut / bas.

Le haut-parleur reçoit la même sortie des puces que PA2 : son niveau en
écoute FM est donc limité par cette entrée. Mesure du 12 décembre 2026
(tonalité 1 kHz du LibreSDR, 434,2 MHz) : le niveau croît linéairement avec
le gain DAC du registre 0x48 (bits 3:0 ; 4 donne le double de 2), environ
±145 points par kHz d'excursion au gain 2 ; la sortie bute à 0 et vers 3100
(≈ 2,5 V : la sortie elle-même, pas l'ADC), et le bas est atteint en premier
(repos à 1208).

| gain DAC (Gain2 59) | ±3 kHz | ±5 kHz |
|---|---|---|
| 2 (avant le 12 décembre) | 781 – 1634 | 501 – 1906 |
| 3 | 560 – 1849 | 137 – 2277 |
| 5 (écoute FM maintenant, +8 dB) | 138 – 2280 | écrêté en bas |

L'écoute FM (VFO en service et VFO surveillés) est donc au gain 5 : rien
n'écrête jusqu'à ±3 kHz (APRS, l'essentiel de la phonie), seules les crêtes
au-delà de ±3,5 kHz touchent le bas. L'AM et les décodeurs gardent leurs
niveaux. Aucun atténuateur réglable n'existe sur PA2 (l'ADC n'a pas de gain,
les résistances internes de la broche déplacent le repos de ±30 points
seulement). Menu Audio du RT-950 : Mic, Voice, Gain dec (« Gain RX »,
« DAC test » et « Pot/reg » retirés : sans effet sur ce poste, le volume est
le bouton).

Spectre audio du VFO en service : le haut des barres est le bord
d'écrêtage de cette entrée (−3 dBFS : la plus forte tonalité propre fait
1208 points, −4,6 dBFS, et lit −2,8 dBFS sur les 3 cases d'une barre). Les
barres sont bleues, cyan puis jaunes vers le haut. Quand l'entrée écrête
(un échantillon à 0 ou au-dessus de 3060, squelch ouvert ; le souffle du
squelch fermé ne compte pas), les barres qui dépassent les 3/4 de la hauteur
passent au rouge pendant 0,4 s. Vérifié le 12 décembre 2026 au LibreSDR
(1 kHz, 434,2 MHz) : ±3 kHz reste propre (138 – 2280, haut jaune), ±3,5 kHz
touche le bas, ±4 kHz est rouge.

### Calcul flottant

Le processeur est un Cortex-M4F. Les décodeurs qui calculent en simple
précision sur chaque échantillon (`rt950_fpu_files` dans `meson.build`) sont
compilés pour son unité de calcul flottant : en logiciel le décodeur POCSAG
mettait 59 ms pour 50 ms d'audio, il en met 14. Le noyau (portage Cortex-M3)
ne sauvegarde pas les registres de cette unité : ces fichiers ne doivent
s'exécuter que dans le fil `rtx`.

### Veille : VFO APRS, double et triple veille

Un des trois VFO peut être désigné « APRS » (Modes → APRS → AprsVFO) : sa
fréquence est surveillée pour le décodeur APRS. **Channels → DualW** (ON par
défaut, 12 décembre 2026) fait surveiller en plus les autres VFO en FM, avec
ou sans VFO APRS ; sur OFF, seule la fréquence APRS reste surveillée. Chaque
fréquence surveillée l'est par la puce de sa bande (A en VHF, B en UHF) :

- une puce qui n'a qu'une fréquence y reste ;
- une puce qui en a plusieurs (trois fréquences VHF par exemple) passe de
  l'une à l'autre toutes les 100 ms, comme la veille complète du firmware
  F4HWN de l'UV-K5 ; le VFO en service revient une fois sur deux ;
- un VFO qui reçoit garde sa puce jusqu'à 1 s après la fin du signal (le
  haut-parleur le joue, sa ligne passe en vert et porte le S-mètre) ; une
  porteuse sur la fréquence APRS la garde jusqu'à 300 ms après (la fin de la
  trame), pour le décodeur seulement ;
- dès qu'un VFO est entendu, sur l'une ou l'autre puce, plus aucune puce ne
  change de fréquence jusqu'à 1 s après la fin du signal : il n'y a qu'un
  chemin audio, et une puce qui changeait de fréquence à côté de celle
  entendue faisait claquer le haut-parleur (sorties additionnées) ;
- pas de veille pendant 4,2 s après une émission en phonie ; après une trame
  APRS elle reprend au bout de 0,3 s (30 décembre 2026) ; on émet toujours
  sur le VFO en service ;
- un VFO laissé sur un canal mémoire (MR) est surveillé **sur ce canal**, avec
  son CTCSS / DCS (19 décembre 2026). Les VFO qui ne sont pas affichés gardent
  dans leur enregistrement la fréquence VFO qu'ils retrouvent en quittant MR ;
  ce qu'ils écoutent vraiment, leur canal mémoire, est relu de la mémoire
  (`state.c` `rt950_vfoChSync`, `state.h` `rt950_vfoCh`) et sert aussi bien à
  la veille qu'à l'écran. Avant, l'écran montrait la fréquence VFO sous le
  numéro de canal et la veille écoutait cette fréquence, avec les codes du
  VFO et non ceux du canal.

**Envoi d'une trame APRS** (30 décembre 2026) : le canal doit être libre,
puis rester libre pendant une attente tirée au hasard par tranches de
300 ms, pour que deux postes qui attendaient la même fin de trame ne partent
pas ensemble. Avec **Modes → APRS → TxWait** sur ON, la trame attend aussi
que les autres VFO soient silencieux, sans aller regarder la fréquence APRS.
GPS activé mais pas encore synchronisé : la balise n'est pas envoyée et le
poste ne bascule pas sur le VFO APRS.

**Fin de réception avec CTCSS** : le souffle de fin n'est plus tenu plus
longtemps que sans tonalité (la tenue de la tonalité ne garde l'audio ouvert
que si la porteuse est encore là).

Pendant la veille, chaque VFO garde **son propre CTCSS / DCS** (16 décembre
2026) : le code du VFO regardé est programmé sur la puce pendant qu'elle
l'écoute, et le squelch sous-porteuse d'OpMode_FM suit le VFO réellement
entendu. Avant, le CTCSS du VFO en service était appliqué à toutes les
fréquences : un VFO programmé sans CTCSS restait muet quand on était sur un
VFO qui en avait, et à l'inverse un VFO à CTCSS était entendu sans son code
dès qu'un autre VFO était en service. La fréquence APRS reste écoutée en
squelch de porteuse (le décodeur doit voir toutes les trames), et la largeur
de bande d'un VFO regardé est toujours celle du VFO en service. Les deux
sorties audio étant additionnées sur une seule entrée du microcontrôleur et
sur le haut-parleur, une seule est ouverte à la fois : le VFO qui reçoit,
sinon la puce sur l'APRS.

### Digipeater APRS (Modes → APRS → Digi)

Le répéteur suit la règle « New N-Paradigm », comme la carte RP2040 du projet
SARSAT : le niveau choisi dit jusqu'où le poste répète — **WIDE1**,
**W1+W2** ou **W1-2-3** (cumulatif). Une trame est répétée quand la première
adresse de chemin encore inutilisée est `WIDEn-N` avec *n* dans le niveau
choisi et *N ≥ 1* : le compteur de sauts est décrémenté (`WIDE2-2` →
`WIDE2-1`, l'alias garde son nom) et l'indicatif du poste est inséré devant,
drapeau H posé, pour que chaque saut reste visible :
`F4DVK-3*,WIDE2-1`. L'alias prend son propre drapeau H quand son dernier saut
est consommé (`WIDE1-1` → `F4DVK-3*,WIDE1*`). Faute de place (huit adresses de
chemin déjà, ou trame pleine), l'alias lui-même devient l'indicatif.

Le poste ne répète jamais ses propres trames, ni une trame qui porte déjà son
indicatif dans le chemin (preuve qu'elle est déjà passée par lui), ni la même
trame (source, destination, informations, quel que soit le chemin) deux fois
en 30 s.

Chaque trame répétée est signalée : la fiche de station qui s'ouvre à la
réception porte, en vert à côté du type de trame, **`RPT`** suivi de ce qui
reste du chemin (`RPT WIDE2-1`, `RPT WIDE1` quand le dernier saut vient d'être
consommé). Le menu Digi compte les trames répétées et les doublons écartés
depuis l'allumage.

### Liaison par le câble

Le câble de programmation porte aussi la liaison des réglages : les trames de
l'appli (`btlink_RD55.h`), les mêmes que par Bluetooth, à 115200 bauds, poste
allumé normalement et quel que soit le réglage Bluetooth. Une réponse repart
par où la demande est venue. La page
[MultiRX Web](https://f4dvk.github.io/MultiRX_Web/) s'en sert (bouton
« Câble ») pour les canaux, la photo SSTV, la table des satellites et le patch
SSB. Seule la trame de vitesse du module (SPEED) n'a pas de sens sur le câble
et reste sans réponse. Le journal de la console partage la ligne : le
programme côté ordinateur saute ce qui n'est pas une trame.

### Bluetooth

Le module est un pont série transparent (service FFE0, données FFE1) : l'appli
Android du RD-55 s'y connecte telle quelle. Il démarre à 9600 bauds ; l'appli
« MultiRX Link », commune à tous les postes de la famille et tenue dans son
propre dépôt ([f4dvk/MultiRX_Link](https://github.com/f4dvk/MultiRX_Link)), le
fait passer à 115200 (trame SPEED, puis 20 octets sur la caractéristique FF31
du module), affiche le nom du poste connecté et offre un onglet « Écran » : la
copie de l'écran à trois VFO, avec choix du VFO, de la fréquence et du mode.
Les onglets des fonctions propres au RT-950 n'apparaissent que lorsqu'un
RT-950 a répondu sur la liaison : « Canaux » (lire, créer, modifier et
supprimer les canaux mémoire), « Satellites » et « HF ». Protocole :
`platform/drivers/BT/btlink_RD55.h`.

Depuis MultiRX Link 1.2.0 : les onglets sont rangés dans un menu (bouton en
haut à gauche), et le bouton de connexion laisse choisir le poste (RD-55,
RT-950, UV-5R Mini) quand plusieurs sont allumés. L'onglet « Canaux » vaut
aussi pour le RD-55. Un canal passe en 42 octets : les 34 d'avant, puis la
latitude et la longitude de la station en millionièmes de degré (0x7FFFFFFF :
aucune) ; le firmware accepte encore les 34 octets d'une appli plus ancienne.

- **Relais** : liste des relais dans un rayon de 10 à 200 km autour du
  téléphone ou d'un locator. Sources : la liste du REF (France, avec la
  position des relais), hearham.com (monde), et les fréquences aviation
  d'OurAirports (118-137 MHz, AM, réception seule, canal nommé « LFPG TWR »).
  Seuls les relais que le poste sait recevoir sont proposés. Un appui sur un
  relais ouvre l'éditeur avant la création du canal ; « Tout » les coche tous.
- **Carte** : les relais dont le poste a le canal, ou les relais proposés, en
  pylônes ; notre position ; la distance et l'azimut dans la fiche du relais.
- **Position** : lecture du GPS du téléphone, envoyée au poste (trame POSSET
  0x26). Aucun firmware ne s'en sert encore.

### Liste des canaux (Channels → ChList), locator et distance

MENU → Channels → ChList montre les canaux mémoire, en plein écran (240 × 320) : la fiche du canal en haut, six canaux dessous. Pour le canal
sous le curseur : le nom, la fréquence, le décalage et la tonalité d'émission et, quand le canal porte une
position, son **locator** (6 caractères). Dès que le GPS a un point, la
boussole donne la direction de la station, avec la distance et l'azimut ;
sans point GPS, « GPS ? » les remplace.

La position d'un canal vient de l'appli MultiRX Link (onglets Relais et
Canaux) : elle est rangée dans le champ `ch_location` du canal, resté libre
jusque-là, donc les canaux déjà enregistrés restent valables (ils n'ont
simplement pas de locator). Elle ne se saisit pas sur le poste.

| Touche | Dans la liste |
|---|---|
| HAUT / BAS | canal précédent / suivant ; la liste tourne (du dernier au premier et inversement) |
| MENU | le poste va sur ce canal |
| # | éditer le canal dans un tableau |
| * deux fois (en 3 s) | supprimer le canal (le canal APRS, en fin de liste, reste) |
| EXIT | retour |

**Tableau d'édition** : une copie du canal est modifiée, le poste ne change
pas de fréquence et rien n'est écrit avant « Enregistrer ». HAUT / BAS choisit
la ligne, MENU entre dans la ligne (MENU valide, EXIT annule).

| Ligne | Valeur |
|---|---|
| Nom | le clavier de saisie du poste |
| RX | chiffres (« 1456125 » = 145,6125 MHz, * efface) ou HAUT / BAS par 12,5 kHz ; l'émission garde son décalage |
| Decal | simplex, ±0,6, ±1,6, ±7,6, ±9,4 MHz, ou chiffres en kHz (# : signe) |
| Ton TX, Ton RX | aucun ou une tonalité CTCSS (un code DCS est gardé tant qu'on n'y touche pas) |
| Puiss | basse, moyenne, haute |
| Larg | large 25 kHz, étroit 12,5 kHz |
| Mode | FM, DISC, AM (réception) |
| Enregistrer | écrit le canal et revient à la liste |

EXIT avec des changements non enregistrés prévient une fois, puis quitte.
La tuile Banks a quitté le menu : ces postes n'ont pas de banques.

### Clavier et molette

Dans MENU et ses sous-menus à tuiles (3 par ligne, 2 lignes par page) : les
flèches ↑ / ↓ passent d'une ligne à l'autre dans la même colonne (de page en
page, et de la dernière ligne à la première), ← / → et la molette d'une
tuile à la suivante. La molette compte un pas par cran (2 changements des
contacts par cran sur ce poste). Tournée vers la droite, elle monte la
fréquence du VFO, passe au canal mémoire suivant, à la tuile suivante, et
monte la valeur réglée dans un menu.

### Pas de fréquence : 26‑30 MHz à part, saisie sans arrondi

Le **pas des 26‑30 MHz est enregistré à part** (comme sur le RM‑08) :
MENU → **Step** règle le pas de la bande CB tant que le VFO est dans
26‑30 MHz, et celui du VFO partout ailleurs — plus besoin de le changer à
chaque passage de la CB vers la VHF/UHF. Il est rangé dans l'octet
`dmr_rxts` des réglages, que ce poste n'utilise pas (`CONFIG_NO_DMR`), donc
la structure enregistrée ne bouge pas ; défaut 10 kHz.

La **saisie de fréquence n'arrondit plus au pas** : la fréquence tapée reste
telle quelle, seules les limites de bande s'appliquent. Le pas ne sert plus
qu'aux **flèches et au rotateur**, qui **recalent sur la grille** : un pas
vers le haut ou vers le bas, une fréquence hors grille rejoignant d'abord la
valeur normalisée suivante dans ce sens (`v6_stepMove`, `ui_v6.c`). Sur
26‑28 MHz avec un pas de 10 kHz, la grille est celle de la CB — 26,965 /
26,975 / 26,985… — décalée de 5 kHz par rapport aux multiples. Le TX suit le
RX du même écart, et le déplacement est refusé s'il sortait des bandes.

### DTMF du clavier en émission

Pendant que le PTT émet en FM, le clavier n'envoie plus que du DTMF : une
touche 0‑9, * ou # tenue sort sa paire de tonalités à la place du
microphone, tant qu'elle est tenue, comme le fait le firmware d'origine et
comme le RM‑08. Les quatre flèches envoient A, B, C et D — la quatrième
colonne de la norme, à 1633 Hz, que ce clavier n'a pas : ↑ = A (ligne du
1‑2‑3), ↓ = B (4‑5‑6), ← = C (7‑8‑9), → = D (*‑0‑#). La molette, qui envoie
les mêmes codes que ↑ et ↓, n'en fait pas partie (`rt950_knobLast`).

Toutes les autres touches du clavier (ENTER, ESC, ABC et V/M) restent sans
effet tant que le PTT est enfoncé : plus de changement de fréquence ni de menu ouvert
pendant l'émission. Les trois touches latérales ne sont pas touchées, le
1750 Hz et le monitor servant justement pendant l'émission : une fonction
posée sur ABC ou V/M, elle, ne part plus sous PTT. Clavier verrouillé :
pas de DTMF non plus.

Les tonalités sont fabriquées par le microcontrôleur (`afsk_tone2`,
`aprs_tx.c`) et passent par le chemin audio du 1750 Hz
(`SOURCE_MCU → SINK_RTX`), les générateurs du BK4829 n'étant pas utilisés
ici. Durée : au moins 70 ms même sur un appui bref, 60 ms de microphone
entre deux chiffres pour que deux appuis sur la même touche s'entendent
séparés, arrêt de sûreté au bout de 4 s si l'événement de relâchement se
perdait. Niveau : 19000 de crête, soit environ 1,0 et 1,3 kHz d'excursion
pour les deux tonalités (écart de 2 dB entre les groupes, comme en
téléphonie), volontairement sous le limiteur vers 3 kHz où le niveau n'est
plus proportionnel — le 1750 Hz, lui, est à 24200 pour 2,85 kHz.

## Mémoire : mode 224 Ko

Le firmware fait passer la puce en mode 224 Ko de RAM (octet d'option EOPB0 ;
la protection en lecture n'est jamais touchée). Dans ce mode, seuls les 128
premiers Ko de la flash sont rapides : le code critique y est regroupé (bloc
« hot » du script d'édition de liens, `_hot_end` doit rester sous 0x08020000
-- vérifier après chaque ajout : en le dépassant, `memcpy`, l'arithmétique
logicielle et les boucles de réception passaient dans la partie lente et
tout le poste ralentissait).

Le code qui travaille échantillon par échantillon tourne en RAM, sans
attente, mais seulement quand il sert : ce qui ne tourne jamais en même
temps partage **une seule zone** (OVERLAY du script d'édition de liens,
`platform/targets/RT-950/overlay_RT950.h`), où chaque groupe est copié
depuis la flash au moment où il démarre :

| Groupe | Contenu |
|---|---|
| satellites | SGP4 (`satorbit.c`) et dessin du ciel, pendant l'écran Satellites |
| HF | FT8, FT4, CW, RTTY, APRS 300 Bd et leur spectre (écran HF) |
| SSTV, POCSAG, sondes, ISM, marine, ACARS | le décodeur en cours |

Un décodeur charge son groupe à son démarrage et le garde jusqu'à son arrêt ;
l'écran Satellites attend, sans bloquer, que le décodeur de la zone se soit
arrêté. SARSAT et APRS (qui tournent aussi en fond) restent dans la flash
rapide. La zone fait la taille du plus gros groupe (ISM, 19,5 Ko) : 47 Ko de
RAM rendus au tas par rapport à des décodeurs tous en RAM à demeure. Ce que
le reste du firmware lit d'un décodeur arrêté reste en flash (section
`.restext`, `sstv_getView`).

Les bibliothèques mathématiques liées sont en virgule flottante logicielle
et dans la flash lente : dans les décodeurs compilés pour le FPU, pas de
`log10f`, `sinf`, `cosf` par échantillon (approximations en ligne), et
`-fno-math-errno` pour que `sqrtf` soit l'instruction `vsqrt`.

L'image ne tient plus dans 96 Ko. Sur un poste encore dans ce mode (un poste
neuf), la toute première chose faite au démarrage (`rt950_ramEarly`, appelée
par `Reset_Handler` avant toute utilisation de la RAM) est d'écrire EOPB0 puis
de redémarrer : le poste redémarre donc une fois de lui-même après le premier
flash. Si l'écriture ne tient pas, il s'arrête là sans réessayer ; on le
remet alors en mode UPDATE pour lui donner un autre firmware.

Bascule validée sur un poste d'usine le 5 décembre 2026. La version
`rt950-v2026.12.05`, antérieure, ne démarre pas sur un poste en 96 Ko.

Le firmware d'usine continue de fonctionner sur un poste en mode 224 Ko.

### Lecture rapide de la flash externe

La flash SPI externe est sur les broches de SPI2 (PB13 / PB14 / PB15, CS
PB12), pilotées bit à bit à environ 0,5 MHz (23 Ko/s). Pour les lectures
longues, les mêmes broches passent le temps de la lecture au périphérique
SPI2 (7,5 MHz, environ 300 Ko/s) puis sont rendues (`fastRead`,
`nvmem_RT950.c`). Vérifié sur le poste : 1,15 Mo lus deux fois sans un octet
de différence avec la lecture lente (commande console `ESC ! V`). S'en
servent : l'image reçue et sa vignette, l'image à émettre pendant View,
l'historique et la table des satellites. Les écritures et les réglages
restent sur la lecture lente.

La table des couleurs de l'écran 160 × 128 (`fbLut`, 8 Ko) est en RAM et non
plus dans la flash rapide, pour y laisser de la place.

## Construire

```
./build.sh rt950          # release/sarsat_rt950.bin et release/sarsat_rt950.BTF
```

Image Docker `ghcr.io/openrtx/openrtx-devcontainer`. `tools/rt950_btf.py`
fabrique le .BTF (format de mise à jour Radtel) et sait le relire. Après une
modification du seul script d'édition de liens, supprimer
`build_cm3/openrtx_rt950` : ninja ne refait pas l'édition de liens.

Appli Android : `cd android && ANDROID_HOME=~/Android/Sdk ./gradlew assembleDebug`.

Les trames à répéter attendent leur tour : quand le canal est occupé ou que
le poste émet déjà, jusqu'à quatre trames sont gardées en file et partent
l'une après l'autre dès que le canal est libre. Une trame qui attend depuis
plus de 30 s est abandonnée.

## Flasher

Par le câble de programmation, depuis un navigateur avec la page
[MultiRX Web](https://f4dvk.github.io/MultiRX_Web/), ou avec
`firmware_upload.py` du dépôt Hertzz58/Radtel-RT950-Pro-Firmware :

```
python3 firmware_upload.py upload /dev/ttyUSB0 release/sarsat_rt950.BTF
```

Le firmware reconnaît la demande de mise à jour sur le câble et redémarre dans
le chargeur. Si le poste ne démarre plus : bouton laissé sur marche, retirer
la batterie, tenir les deux touches latérales du bas, remettre la batterie en
les tenant (mode UPDATE ; éprouvé sur un poste qui redémarrait en boucle),
puis la même commande avec `--ptt`. Le chargeur d'usine (12 Ko en 0x08000000) n'est jamais réécrit.

### Retour au firmware d'usine

Chaque release joint `sarsat_rt950_retour_usine_unique.BTF` : le firmware
Radtel V0.30 suivi d'un petit programme (`tools/usine_unique/`, 428 octets)
qui, au premier démarrage, remet les octets d'option du microcontrôleur comme
à la sortie d'usine (96 Ko de RAM au lieu des 224 Ko que notre firmware
active), redémarre, puis laisse la place au firmware Radtel. Il se flashe
comme un firmware, par la page ou par `firmware_upload.py`. Essayé sur un
poste le 29 décembre 2026. Si la remise des octets d'option échoue, la LED
verte clignote et le chargeur reste utilisable.

Pour le refaire à partir d'un autre fichier Radtel :

```
python3 tools/rt950_usine_unique.py RT_950Pro_Vx.BTF retour.BTF
```

Les réglages, les canaux et les calibrations de notre firmware restent dans
la flash externe (0x062000–0x071FFF) : ils se retrouvent en reflashant notre
firmware. Le firmware Radtel écrit en revanche dans sa propre zone et efface
au moins le secteur 0x021000, qui tombe dans l'image SSTV reçue. Pour garder
une copie de tout avant de changer de firmware, et la remettre ensuite (la
console du câble, commandes `ESC ! F` et `ESC ! X`) :

```
python3 tools/rt950_flash_sauve.py /dev/ttyUSB0 000 090 sauvegarde.bin
python3 tools/rt950_flash_remet.py /dev/ttyUSB0 sauvegarde.bin 000 090 --reset
```

La remise ne réécrit que les secteurs qui diffèrent de la copie.

## Restes de mise au point

`RT950_BOOTLOG` (hwconfig.h) laisse sur la console du câble le journal de
démarrage, les touches, l'étalonnage de puissance lu, la trace d'émission, et
des commandes de banc (ESC `!` puis) :

| Commande | Effet |
|---|---|
| `P0` / `P1` | alimentation du module Bluetooth |
| `B0`..`B5` | sonde série du module : arrêt, 9600, 19200, 38400, 57600, 115200 bauds |
| `Wrrvvvv` / `Rrr0000` | écrit / lit le registre `rr` de la puce radio en service (`F0`, `F1` : les deux fréquences du filtre correcteur, en Hz) |
| `A0`..`A2` | entrée audio PA2 en analogique, tirage haut, tirage bas, puis son niveau |
| `A3` / `A4` | la même mesure sur PA0 (VOX du firmware d'usine) et PA1 (batterie) |
| `D0` | restitue jusqu'à 1,4 s de l'audio vu par le décodeur (8 bits, en hexadécimal) ; bloque le décodeur ~7 s |
| `T1` / `T0` | charge du décodeur affichée toutes les 5 s, compteurs AIS ; `T2` : de plus, pas d'analyse FSK en ISM |
| `C0` | compare le groupe chargé dans la zone de code en RAM à sa copie en flash |
| `M0` | mémoire des décodeurs (arène, pic, blocs) et du tas ; trames du journal du décodeur en cours, salves SARSAT |
| `J0`..`J4` | émission SSTV sans l'émetteur, mode 0..4 (Scottie 1, Martin 1, PD90, PD120, Robot 36) : temps de fabrication des blocs de 75 ms et du décodage JPEG anticipé, blocs qui dépasseraient (traits sur l'image) ; bloque le fil du poste le temps du calcul |
| `Hovvvvv` | SI4732 par son fil : `o` = 0 arrêt, 1 FM, 2 AM, 3 LSB, 4 USB (`vvvvv` = kHz en hexadécimal), 5 volume, 6 BFO, 7 filtre, 8 recherche (1 haut, 0 bas), 9 accord ; répond niveau, SNR, écart de fréquence, état du patch. Ne pas s'en servir avec l'écran HF ouvert (il reprend la main) |
| `Kpppnvv` | broche `n` (hex) du port `pp` (0A..0E) en sortie, `vv` = 00 / 01 |
| `G0` / `G1` | PB8 bas (micro du poste) / haut ; `G2` / `G3` : ampli allumé et haut-parleur interne / éteint |
| `S0`..`S3` / `S-` | entrée capturée par les décodeurs : PA0..PA3 / retour à PA2 |

Émetteurs d'essai pour LibreSDR / PlutoSDR (434,2 MHz par défaut, faible
niveau ; ils remettent l'émetteur du SDR dans l'état trouvé -- si son
oscillateur d'émission était sous tension, il laisse fuir une porteuse :
`iio_attr -c ad9361-phy altvoltage1 powerdown 1` l'éteint) :

| Outil | Trames |
|---|---|
| `tools/pocsag_libresdr.py` | POCSAG 512 / 1200 / 2400 Bd, texte ou numérique (`--format`) |
| `tools/acars_libresdr.py` | ACARS (AM, MSK 2400 bit/s) |
| `tools/ism_libresdr.py` | capteur Nexus et télécommande EV1527 (OOK) |
| `tools/sonde_libresdr.py` | radiosondes M10 / M20, altitude = 1000 m + n° de trame |
| `tools/sarsat_libresdr.py` | balise 406 1re génération, trame longue ; refuse 405,9–406,2 MHz |
| `tools/ais_libresdr.py` | AIS message 1, MMSI 227000000 + n ; refuse la bande marine |
| `tools/aprs_libresdr.py` | APRS (AX.25, AFSK 1200), TEST-1, « Essai n » |
| `tools/sstv_libresdr.py` | SSTV Robot 36, mire de barres et numéro de l'image ; `--wav` pour l'audio seul |

Essai du 6 décembre 2026 avec ces outils (atténuation 15 dB) : chaque décodeur
lancé par l'appli reçoit ses trames (4 sur 4, une image SSTV sur 1), et après
sa sortie la mémoire des décodeurs revient exactement à celle du mode FM
(commande `M0`).

Bancs hôte : `tests/decoders/test_dec` (décodeurs sur fichier .wav) et
`tests/decoders/test_ais` (`sweep lp hp` : taux de décodage selon le rapport
signal / bruit, `RT950_BOARD=1` pour le filtre de la carte).

## Sources

- firmware d'usine Radtel V0.27 / V0.30 (analyse seulement, non redistribué) ;
- [nicsure/nicAI950](https://github.com/nicsure/nicAI950) : séquences radio et écran relevées sur le poste ;
- [Hertzz58/Radtel-RT950-Pro-Firmware](https://github.com/Hertzz58/Radtel-RT950-Pro-Firmware) : brochage, chargeur, format .BTF, protocole de mise à jour ;
- Sarsat UV-K1 RP2040 (f4hwn v6) : réglages du BK4829 pour SARSAT, sondes et AM ;
- [armel/uv-k1-k5v3-firmware-custom](https://github.com/armel/uv-k1-k5v3-firmware-custom) (F4HWN) : temps de la double / triple veille ;
- [kgoba/ft8_lib](https://github.com/kgoba/ft8_lib) (MIT) : tables, CRC et messages FT8, `lib/ft8_lib` ;
- Silicon Labs AN332 : commandes du SI4732 ; FerriteFW : faits sur le câblage du SI4732 et de l'audio (aucun code repris, licence non commerciale) ;
- CEC de KD8CEC (UV-K5 avec SI4732) : idée de la présentation de l'écran HF.
