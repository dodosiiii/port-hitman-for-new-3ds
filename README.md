# Hitman: Codename 47 — Port New 3DS

Portage non officiel du moteur de **Hitman: Codename 47** (2000, IO Interactive) pour **Nintendo 3DS / New 3DS**.

---

##  Avertissement légal / Legal Disclaimer

* Ce dépôt contient **uniquement du code source open-source et des outils de conversion**.
* **Aucun fichier ni ressource sous copyright n'est inclus** (pas de textures, modèles 3D, sons, musiques ou scripts du jeu).
* Vous **devez posséder une copie légale** de *Hitman: Codename 47* sur PC (version GOG, Steam ou CD originale) pour extraire et convertir vous-même vos données.
* **Ne partagez jamais et ne publiez jamais le fichier généré `data.c47p`** (sur GitHub ou ailleurs) : il contient l'intégralité des ressources propriétaires du jeu original.

---

##  État actuel du projet

Le projet est actuellement un **moteur d'exploration 3D de scènes** (visualiseur de niveaux complets) :
* ✅ Rendu 3D natif accéléré par le GPU PICA200 via **Citro3D** avec shaders personnalisés.
* ✅ Support des **13 missions principales** du jeu d'origine (Hong Kong, Colombie, Budapest, Rotterdam, Asile...).
* ✅ **Barre de chargement** au lancement de chaque niveau avec pré-chargement complet de la carte en mémoire.
* ✅ **Caméra Libre** fluide pour survoler et inspecter l'intégralité des décors du jeu sans contrainte.
* ✅ Mode caméra 3ᵉ personne avec déplacement de l'Agent 47, collisions et détection du sol.
* ✅ Conversion des maillages de personnages en pose statique via leurs données de squelette.
* ✅ Gestion intelligente du cache de textures LRU (élimination des clignotements).
* ✅ Aperçu des scènes du menu d'origine, pages d'options et crédits ; exploration des missions et aperçus statiques des scènes de cinématiques.
* ✅ Boucle jouable initiale de la mission 1 : démarrage depuis « Jouer », attaque rapprochée, garde alerte basique, cible/objectif et sortie.
* ✅ Mouvement procédural initial d'Agent 47 : bobine marche/course, inclinaison saut et posture d'attaque sur le modèle statique.
* ✅ Lecture initiale des scripts `.SDL` convertis : dialogues, objectifs et alarmes influencent maintenant le runtime.
* ✅ Lecture initiale des pistes PCM via `ndsp`.
* ✅ Sauvegarde locale atomique des options, de la distance d'affichage, des missions réussies et des portes ouvertes.
* ✅ IA gardes enrichie : patrouille, vision, ouïe, alerte, poursuite, combat et retour progressif à la patrouille.
* ⏳ *En cours de développement* : lecture des animations squelette (.ANM / .MOR), cinématiques pleinement animées, ragdoll physique et scripts SDL complets.
* ⚠️ Plusieurs textes et contrôles du menu sont des objets d'interface spéciaux, pas des maillages ; leur rendu fidèle n'est pas encore pris en charge.

---

##  Comment convertir vos fichiers de jeu

### Prérequis sur votre PC
1. **Python 3.10+** installé.
2. La bibliothèque **Pillow** :
   ```bash
   pip install pillow
   ```
3. L'outil **tex3ds** (inclus avec devkitPro dans `C:\devkitPro\tools\bin\tex3ds.exe`).
4. Votre dossier de jeu PC (ex : `C:\GOG Games\Hitman Codename 47`).

---

### Méthode 1 : Avec l'outil graphique (Recommandé)

Lancez l'interface tout-en-un à la racine du projet :
```bash
python c47tool.py
```

1. **Onglet 1 · Convertir** :
   * Cliquez sur **« Parcourir… »** à côté de *Dossier du jeu* et sélectionnez votre dossier d'installation (*Hitman Codename 47*).
   * Choisissez un dossier de sortie (par exemple `convertion`).
<<<<<<< HEAD
   * Cliquez sur **« ▶ Lancer la conversion »**.
   * Les 13 missions, modèles 3D et textures sont convertis au format optimisé 3DS. Les scènes de menu et les archives de cinématiques contenant `Pack.SPK` sont également incluses.
   * Les maillages skinnés sont convertis dans leur pose statique ; les animations ne sont pas encore jouées.
   * Les UV et couleurs de lightmaps sont converties selon les conventions de la scène. Après une mise à jour du convertisseur, refaites la conversion puis l'empaquetage : les anciens fichiers ne sont pas corrigés automatiquement.
=======
   * Cliquez sur **« Lancer la conversion »**.
   * Les 13 missions, modèles 3D et textures sont convertis au format optimisé 3DS.
>>>>>>> e77659ffb3bd77c2a95ae1e929d11e232876884c

2. **Onglet 2 · Empaqueter** :
   * Cliquez sur **« Créer data.c47p »**.
   * Cela fusionne tous les fichiers convertis dans une seule archive ultra-rapide sans compression `data.c47p` (~280 Mo).
   * Cliquez sur **« Copier sur la carte SD… »** et sélectionnez la racine de votre carte SD.

---

### Méthode 2 : En ligne de commande

```bash
# 1. Conversion des données (missions, menus et scènes de cinématiques)
python tools/c47conv.py "C:\chemin\vers\Hitman Codename 47" build/phase2 --all

# 2. Création de l'archive pour la 3DS
python tools/c47pack.py build/phase2 data.c47p
```

L'option `--no-frontend` permet d'ignorer volontairement les scènes de menu et de cinématiques.

---

##  Installation sur la console 3DS

Copiez les fichiers sur votre carte SD selon l'arborescence suivante :

```text
SD:/
└── 3ds/
    └── hitman47/
        ├── hitman47.3dsx    <-- L'application homebrew
        ├── hitman47.smdh    <-- Icône et métadonnées
        └── data.c47p        <-- Le paquet de données converti
```

Lancez ensuite **Hitman 47** depuis le **Homebrew Launcher**.

---

##  Contrôles en jeu

### Menu principal
| Bouton | Action |
|---|---|
| **Croix Haut / Bas** | Parcourir le menu ou les listes |
| **Croix Gauche / Droite** | Parcourir rapidement une liste |
| **A** | Ouvrir une page, afficher une cinématique ou explorer une mission |
| **B** | Revenir au menu précédent |
| **START** | Quitter l'application |

Le menu d'accueil conserve les maillages visuels d'origine lorsqu'ils sont disponibles. La sélection et les indications restent affichées sur l'écran inférieur ; certains sous-menus peuvent donc apparaître incomplets. Les cinématiques sont pour l'instant des aperçus de scène sans animation ni son.

### Écran de chargement
Au lancement de la mission, l'écran du bas affiche une **barre de chargement en temps réel** (`[####----] XX%`) pendant que l'ensemble des modèles de la carte sont pré-chargés en VRAM pour garantir un affichage fluide sans saccades.

---

### En jeu : Mode Caméra Libre (Mode Exploration)
Ce mode permet de visiter librement l'ensemble des décors et pièces de chaque mission :

| Bouton | Action |
|---|---|
| **Circle Pad** | Déplacement horizontal (Avant / Arrière / Pas chassés) |
| **C-Stick** ou **Croix directionnelle** | Orientation de la vue (Haut / Bas / Gauche / Droite) |
| **B (maintenu)** | Vitesse rapide (Turbo) |
| **X** ou **ZR** | Prendre de la hauteur (monter) |
| **Y** ou **ZL** | Descendre |
| **L / R** | Réduire / Augmenter la distance d'affichage (brouillard dynamique) |
| **A** | Activer / Désactiver le brouillard |
| **SELECT** | Basculer en mode 3ᵉ personne (Agent 47) |
| **START** | Retourner au menu de sélection des missions |

---

### En jeu : Mode 3ᵉ personne (Agent 47)
| Bouton | Action |
|---|---|
| **Circle Pad** | Déplacer l'Agent 47 (avec gestion de collision et hauteur du sol) |
| **B (maintenu)** | Courir |
| **X** | Sauter (depuis le sol) |
| **A** | Attaque rapprochée sur la cible ou le garde le plus proche |
| **C-Stick** ou **Croix directionnelle** | Faire pivoter la caméra en orbite autour de 47 |
| **A** | Interagir avec une porte, un ascenseur ou un objet ramassable ; attaque rapprochée sinon |
| **Y** | Tirer avec l'arme équipée |
| **SELECT** | Revenir en Caméra Libre |
| **START** | Quitter vers le menu |

Sur l'écran tactile du bas : toucher la moitié gauche pour ouvrir l'inventaire,
la moitié droite pour afficher la carte de mission.

---

##  Compilation depuis les sources

Pour recompiler le projet vous-même :
* Installez **devkitPro** avec les paquets 3DS (`devkitARM`, `libctru`, `citro3d`, `picasso`, `tex3ds`).
* Ouvrez un terminal devkitPro / MSYS2 à la racine du projet et tapez :
  ```bash
  make
  ```
* Cela génère `hitman47.3dsx` et `hitman47.elf`.

---

## Licence & Crédits
* *Hitman: Codename 47* est une marque déposée et propriété intellectuelle de **IO Interactive**.
* Le code du moteur de portage et des outils est distribué à des fins éducatives et de recherche.
