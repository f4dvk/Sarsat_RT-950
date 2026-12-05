# Sarsat RT-950 — firmware du RD-55 sur le Radtel RT-950 Pro

Ce dépôt porte le firmware Sarsat du **Baofeng RD-55 Pro** (mêmes menus, mêmes
décodeurs) sur le **Radtel RT-950 Pro**, avec ses **trois VFO** et un affichage
redessiné à la résolution de sa dalle. Il suit le dépôt Sarsat_RD-55 (remote
`rd55`) : les évolutions du RD-55 se récupèrent par `git pull rd55 master`.

> **Poste neuf** : le firmware fait passer la puce en mode 224 Ko de RAM à son
> premier démarrage, puis redémarre. Cette bascule automatique **n'a pas encore
> été essayée** sur un poste d'usine ; voir « Mémoire : mode 224 Ko ».

## Matériel

| Élément | RT-950 Pro | Source |
|---|---|---|
| Processeur | Artery AT32F403A, Cortex-M4F, 1 Mo de flash, 96 Ko de RAM (224 Ko par l'octet d'option EOPB0) | firmware d'usine, nicAI950, Hertzz58 |
| Horloge | quartz 8 MHz × 15 = 120 MHz, comme l'usine (240 MHz plante) | V0.27 0x0801FA90 |
| Radio | 2 × BK4829 (registres du BK4819) : A = VHF (< 280 MHz), B = UHF et HF (< 70 MHz, relais PC4) | nicAI950 `radio.c` |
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

## Ce qui fonctionne (5 décembre 2026)

Essayé sur le poste : démarrage, écran, clavier et molette, réception FM/AM,
décodage APRS, second récepteur APRS (menu Modes → AprsVFO), réception SSTV,
émission (porteuse, puissance d'étalonnage), Bluetooth avec l'appli (connexion,
état, envoi de photo), mise à jour par le câble.

Fait mais **pas encore validé sur l'air** : décodage SARSAT, sondes, POCSAG,
ISM, Marine, ACARS (réglages radio alignés sur le firmware f4hwn v6 de
l'UV-K1) ; niveau des trames APRS émises ; émission SSTV ; correction du niveau
en dBm par bande (Service → DbmCal).

Non fait : réception HF par le SI4732.

### Second récepteur APRS

Un des trois VFO peut être désigné « APRS » : l'autre puce radio y reste à
l'écoute tant que le VFO en service est silencieux. Il faut que les deux VFO
soient sur des bandes différentes (une puce par bande), et une trame APRS qui
arrive pendant une réception phonie est perdue : les deux sorties audio sont
additionnées sur une seule entrée du microcontrôleur.

### Bluetooth

Le module est un pont série transparent (service FFE0, données FFE1) : l'appli
Android du RD-55 s'y connecte telle quelle. Il démarre à 9600 bauds ; l'appli
de ce dépôt (`android/`) le fait passer à 115200 (trame SPEED, puis 20 octets
sur la caractéristique FF31 du module), affiche le nom du poste connecté et
offre un onglet « Écran » : la copie de l'écran à trois VFO, avec choix du VFO,
de la fréquence et du mode. Protocole : `platform/drivers/BT/btlink_RD55.h`.

## Mémoire : mode 224 Ko

Le firmware fait passer la puce en mode 224 Ko de RAM (octet d'option EOPB0 ;
la protection en lecture n'est jamais touchée). Dans ce mode, seuls les 128
premiers Ko de la flash sont rapides : le code critique y est regroupé (bloc
« hot » du script d'édition de liens, `_hot_end` doit rester sous 0x08020000)
et les décodeurs qui travaillent échantillon par échantillon sont copiés et
exécutés en RAM.

L'image ne tient plus dans 96 Ko. Sur un poste encore dans ce mode (un poste
neuf), la toute première chose faite au démarrage (`rt950_ramEarly`, appelée
par `Reset_Handler` avant toute utilisation de la RAM) est d'écrire EOPB0 puis
de redémarrer : le poste redémarre donc une fois de lui-même après le premier
flash. Si l'écriture ne tient pas, il s'arrête là sans réessayer ; on le
remet alors en mode UPDATE pour lui donner un autre firmware.

**Cette bascule au démarrage n'a pas encore été essayée sur un poste en
96 Ko** : le poste de développement avait été basculé par une version
antérieure, depuis le firmware en fonctionnement.

Le firmware d'usine continue de fonctionner sur un poste en mode 224 Ko.

## Construire

```
./build.sh rt950          # release/sarsat_rt950.bin et release/sarsat_rt950.BTF
```

Image Docker `ghcr.io/openrtx/openrtx-devcontainer`. `tools/rt950_btf.py`
fabrique le .BTF (format de mise à jour Radtel) et sait le relire. Après une
modification du seul script d'édition de liens, supprimer
`build_cm3/openrtx_rt950` : ninja ne refait pas l'édition de liens.

Appli Android : `cd android && ANDROID_HOME=~/Android/Sdk ./gradlew assembleDebug`.

## Flasher

Par le câble de programmation, avec `firmware_upload.py` du dépôt
Hertzz58/Radtel-RT950-Pro-Firmware :

```
python3 firmware_upload.py upload /dev/ttyUSB0 release/sarsat_rt950.BTF
```

Le firmware reconnaît la demande de mise à jour sur le câble et redémarre dans
le chargeur. Si le poste ne démarre plus : l'éteindre, le rallumer en tenant
les deux touches latérales du bas (mode UPDATE), puis la même commande avec
`--ptt`. Le chargeur d'usine (12 Ko en 0x08000000) n'est jamais réécrit.

Retour au firmware d'usine : flasher son .BTF de la même façon. Il n'est pas
dans ce dépôt (c'est le firmware de Radtel).

## Restes de mise au point

`RT950_BOOTLOG` (hwconfig.h) laisse sur la console du câble : le journal de
démarrage, les touches, l'étalonnage de puissance lu, la trace d'émission et
des commandes de banc pour le module Bluetooth (ESC `!` `P0`/`P1` : son
alimentation ; ESC `!` `B0`..`B5` : sonde série à 9600…115200 bauds).

## Sources

- firmware d'usine Radtel V0.27 / V0.30 (analyse seulement, non redistribué) ;
- [nicsure/nicAI950](https://github.com/nicsure/nicAI950) : séquences radio et écran relevées sur le poste ;
- [Hertzz58/Radtel-RT950-Pro-Firmware](https://github.com/Hertzz58/Radtel-RT950-Pro-Firmware) : brochage, chargeur, format .BTF, protocole de mise à jour ;
- Sarsat UV-K1 RP2040 (f4hwn v6) : réglages du BK4829 pour SARSAT, sondes et AM.
