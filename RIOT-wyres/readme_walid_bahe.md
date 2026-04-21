# Projet LoRa Mesh Chat - Version Minimaliste

**Auteurs** : Walid Nafis & bahae-ddine moutaouikil  
**Date** : Avril 2026  

---

## Ce qu'on a réalisé

On a développé un **système de chat LoRa avec relais mesh**  :

- **Gestion de salons** (3 max) comme un chat IRC
- **Relais mesh automatique** : les nœuds relayent les messages selon le SNR (signal faible = priorité)
- **TTL 5 sauts** pour éviter les boucles infinies
- **Format simple** : `NODE:TYPE:SALON:ID:TTL:MESSAGE`

**1. Compilation** le projet etait realisé dans un mac 
```bash
cd RIOT-wyres/tests/driver_sx127x
gmake RIOTBASE=~/github/RIOT-OS/RIOT \
      EXTERNAL_BOARD_DIRS=../../boards \
      BOARD=wyres-base all
```
→ Génère `bin/wyres-base/test-driver-sx127x.bin` (27 KB)

**2. Flash avec STM32CubeProgrammer**
- Ouvrir STM32CubeProgrammer (GUI)
- Connecter ST-LINK (mode "Under Reset" si protection RDP active)
- Charger le `.elf` depuis `bin/wyres-base/`
- Start Programming

**3. Test via série**
```bash
# Installer pyserial si nécessaire
pip install pyserial

ls /dev/cu.*
python3 -m serial.tools.miniterm /dev/cu.usbmodem1xxxxxx 115200
```
(Sortie avec `Ctrl+]`)

## � Utilisation

**Initialisation :**
```bash
init                    # Init radio
setup 125 7 5          # BW=125kHz, SF=7, CR=5
channel set 868100000  # 868.1 MHz (EU)
listen                 # Mode écoute
```

**Chat salon :**
```bash
join general           # Rejoindre #general
msg s general Hello!   # Envoyer message
salons                 # Mes salons (max 3)
```

**Monitoring :**
```bash
nodes    # Nœuds détectés (max 10)
hist     # 5 derniers messages
relayq   # État queue relay
```

## ⚙️ Relais Mesh

Les nœuds relayent automatiquement selon :
- **TTL > 0** : message peut être relayé
- **SNR < 5 dB** : signal faible → ajout en queue relay
- **Priorité par SNR** : -10dB relayé en 20ms, +10dB en 300ms
- TTL décrémenté à chaque saut (arrêt si = 0)

**Exemple :**  
NODE1 → (SNR faible) → NODE2 relaye → NODE3 reçoit

## 🔧 Multi-nœuds

Pour tester avec 2 cartes :
1. Modifier `MY_NODE_NAME` dans `main.c` (ligne 26) : `"NODE2"`
2. Recompiler & flasher
3. Lancer `join general` sur les deux
4. Tester : `msg s general Test!`

---

**Config** (main.c) : 3 salons, 10 nœuds, TTL=5, SNR threshold=5dB  
**Limites** : 5 messages en queue relay, historique de 5 messages



