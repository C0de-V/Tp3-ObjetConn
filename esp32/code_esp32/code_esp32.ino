#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// --- CONFIGURATION BLE (identique a app.py sur le Raspberry Pi) ---
const char DEVICE_NAME[]   = "Coffre_ValMarco";
const char SERVICE_UUID[]  = "df0a1236-f7ce-4f49-8ca1-3677b84b58c1";
const char AUTH_REQ_UUID[] = "563a715c-d3c5-4817-9e6d-ee6aec89e223";
const char AUTH_RES_UUID[] = "563a715c-d3c5-4817-9e6d-ee6aec89e224";

// --- BROCHES MATERIELLES ESP32 ---
const uint8_t LCD_ADDR = 0x27;
const int PIN_SERVO    = 16; // RX2 (serrure)
const int PIN_BUZZER   = 4;  // D4  (son via transistor NPN)
const int PIN_PORTE    = 23; // Bouton porte (1er clic = ouvrir, 2e clic = fermer)
const int PIN_LED      = 18; // LED d'etat du coffre

const int COLS[4] = {26, 25, 33, 32};
const int ROWS[4] = {13, 12, 14, 27};

const char KEYS[4][4] = {
  {'1', '2', '3', 'A'},
  {'4', '5', '6', 'B'},
  {'7', '8', '9', 'C'},
  {'*', '0', '#', 'D'}
};

// --- PARAMETRES SERVO ET DELAIS ---
const int ANGLE_VERROUILLE   = 0;
const int ANGLE_DEVERROUILLE = 90;

const unsigned long DELAI_AUTO_VERROU   = 10000; // 10s deverrouille sans ouvrir -> verrouille
const unsigned long DELAI_PORTE_OUVERTE = 15000; // 15s ouvert sans fermer -> alerte

LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

// Caracteristiques BLE
BLECharacteristic *pAuthReqChar = NULL;
BLECharacteristic *pAuthResChar = NULL;

// Variables partagees entre les callbacks BLE et le loop()
volatile bool g_connected     = false;
volatile bool g_hasResponse   = false;
volatile uint8_t g_authResult = 0;

// Etats possibles du coffre
enum EtatCoffre {
  SAISIE_USER,
  SAISIE_PASS,
  ATTENTE_REPONSE,
  DEVERROUILLE
};

EtatCoffre etat = SAISIE_USER;
String userId = "";
String password = "";
char derniereTouche = '\0';

// Timers avec millis()
unsigned long tempsDebarre = 0;
unsigned long tempsOuverture = 0;
unsigned long tempsDerniereToucheMdp = 0;
unsigned long tempsDernierBip = 0;

bool masquerDernierChiffre = true;
bool porteOuverte = false;
bool alerteActive = false;
bool etatClignotement = false;

// --- CALLBACKS BLE ---
class ServerCallbacks : public BLEServerCallbacks {
public:
  void onConnect(BLEServer *pServer) {
    g_connected = true;
    Serial.println("Pi connecte en BLE.");
  }

  void onDisconnect(BLEServer *pServer) {
    g_connected = false;
    Serial.println("Pi deconnecte, relance advertising.");
    pServer->getAdvertising()->start();
  }
};

class AuthResCallbacks : public BLECharacteristicCallbacks {
public:
  void onWrite(BLECharacteristic *pCharacteristic) {
    if (pCharacteristic->getLength() >= 1) {
      uint8_t *data = pCharacteristic->getData();
      g_authResult = *data;
      g_hasResponse = true;
    }
  }
};

ServerCallbacks g_ServerCallbacks;
AuthResCallbacks g_AuthResCallbacks;

// --- SERVOMOTEUR (serrure) ---
void initialiserServo() {
  ledcAttach(PIN_SERVO, 50, 16);
}

void positionnerServo(int angle) {
  angle = constrain(angle, 0, 180);
  unsigned long impulsionUs = map(angle, 0, 180, 500, 2400);
  unsigned long duty = (impulsionUs * 65535UL) / 20000UL;

  ledcWrite(PIN_SERVO, duty);
  delay(400);
  ledcWrite(PIN_SERVO, 0);
}

// --- BUZZER ---
void jouerNote(unsigned int frequence, unsigned long dureeMs) {
  tone(PIN_BUZZER, frequence);
  delay(dureeMs);
  noTone(PIN_BUZZER);
}

void bipTouche() {
  jouerNote(2200, 70);
}

void bipLimite() {
  jouerNote(900, 60);
}

void bipSucces() {
  jouerNote(2000, 140);
  delay(50);
  jouerNote(2600, 200);
}

void bipErreur() {
  jouerNote(1500, 160);
  delay(50);
  jouerNote(1200, 220);
}

// --- AFFICHAGE LCD ---
void afficherLCD(String ligne1, String ligne2) {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(ligne1);
  lcd.setCursor(0, 1);
  lcd.print(ligne2);
}

void afficherInvite() {
  if (etat == SAISIE_USER) {
    afficherLCD("User: " + userId, "*Eff C:Vide #OK");
  } else if (etat == SAISIE_PASS) {
    String etoiles = "";
    for (int i = 0; i < password.length(); i++) {
      if (i == password.length() - 1 && !masquerDernierChiffre) {
        etoiles += password[i];
      } else {
        etoiles += '*';
      }
    }
    afficherLCD("MDP:  " + etoiles, "*Eff D:User #OK");
  }
}

void reinitialiserSaisie() {
  userId = "";
  password = "";
  masquerDernierChiffre = true;
  g_hasResponse = false;
  etat = SAISIE_USER;
  afficherInvite();
}

// --- GESTION DE LA SERRURE ---
void verrouillerCoffre(String raison) {
  noTone(PIN_BUZZER);
  positionnerServo(ANGLE_VERROUILLE);
  digitalWrite(PIN_LED, LOW);

  porteOuverte = false;
  alerteActive = false;
  etatClignotement = false;

  afficherLCD(raison, "Verrouille !");
  delay(1500);
  reinitialiserSaisie();
}

void deverrouillerCoffre() {
  positionnerServo(ANGLE_DEVERROUILLE);
  digitalWrite(PIN_LED, HIGH);
  etat = DEVERROUILLE;

  porteOuverte = false;
  alerteActive = false;
  etatClignotement = false;

  afficherLCD("Deverrouille !", "Btn pour ouvrir");
  bipSucces();
  tempsDebarre = millis();
}

// --- LECTURE DU PAVE NUMERIQUE 4x4 ---
char lireTouche() {
  for (int c = 0; c < 4; c++) {
    digitalWrite(COLS[c], LOW);
    delayMicroseconds(50);

    for (int r = 0; r < 4; r++) {
      if (digitalRead(ROWS[r]) == LOW) {
        char touche = KEYS[r][c];
        digitalWrite(COLS[c], HIGH);
        return touche;
      }
    }

    digitalWrite(COLS[c], HIGH);
  }
  return '\0';
}

// Detecte un clic propre sur le bouton porte (avec anti-rebond)
bool boutonPorteAppuye() {
  if (digitalRead(PIN_PORTE) == LOW) {
    delay(50);
    if (digitalRead(PIN_PORTE) == LOW) {
      while (digitalRead(PIN_PORTE) == LOW) {
        delay(10); // Attend le relachement pour ne compter qu'un seul clic
      }
      delay(50);
      return true;
    }
  }
  return false;
}

// --- AUTHENTIFICATION BLE AVEC LE RASPBERRY PI ---
void envoyerDemandeAuth() {
  if (password.length() < 4 || password.length() > 6) {
    afficherLCD("MDP invalide", "4 a 6 chiffres");
    bipErreur();
    delay(1100);
    password = "";
    masquerDernierChiffre = true;
    afficherInvite();
    return;
  }

  if (userId.length() < 4 || userId.length() > 6) {
    afficherLCD("User invalide", "4 a 6 chiffres");
    bipErreur();
    delay(1100);
    reinitialiserSaisie();
    return;
  }

  if (!g_connected || pAuthReqChar == NULL) {
    afficherLCD("Serveur absent", "Reessayez");
    bipErreur();
    delay(1200);
    etat = SAISIE_PASS;
    afficherInvite();
    return;
  }

  g_hasResponse = false;
  etat = ATTENTE_REPONSE;
  afficherLCD("Verification...", "");

  String payload = userId + ":" + password;
  pAuthReqChar->setValue((uint8_t *)payload.c_str(), payload.length());
  pAuthReqChar->notify();

  unsigned long debut = millis();
  while (!g_hasResponse && (millis() - debut < 5000)) {
    delay(50);
  }

  if (!g_hasResponse) {
    afficherLCD("Timeout serveur", "Pas de reponse");
    bipErreur();
    delay(1400);
    etat = SAISIE_PASS;
    afficherInvite();
    return;
  }

  if (g_authResult == 1) {
    deverrouillerCoffre();
  } else {
    afficherLCD("Acces refuse", "Code invalide");
    bipErreur();
    delay(1400);
    reinitialiserSaisie();
  }
}

void setupBLE() {
  BLEDevice::init(DEVICE_NAME);

  BLEServer *pServer = BLEDevice::createServer();
  pServer->setCallbacks(&g_ServerCallbacks);

  BLEService *pService = pServer->createService(SERVICE_UUID);

  pAuthReqChar = pService->createCharacteristic(
    AUTH_REQ_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_NOTIFY
  );
  pAuthReqChar->addDescriptor(new BLE2902());

  pAuthResChar = pService->createCharacteristic(
    AUTH_RES_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_WRITE
  );
  uint8_t initVal = 0;
  pAuthResChar->setValue(&initVal, 1);
  pAuthResChar->setCallbacks(&g_AuthResCallbacks);

  pService->start();

  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->start();
}

// --- ACTIONS DES TOUCHES ---
void supprimerUnCaractere() {
  if (etat == SAISIE_USER && userId.length() > 0) {
    userId.remove(userId.length() - 1);
    bipTouche();
    afficherInvite();
  } else if (etat == SAISIE_PASS && password.length() > 0) {
    password.remove(password.length() - 1);
    masquerDernierChiffre = true;
    bipTouche();
    afficherInvite();
  }
}

void effacerChampActif() {
  if (etat == SAISIE_USER) {
    userId = "";
  } else if (etat == SAISIE_PASS) {
    password = "";
    masquerDernierChiffre = true;
  }
  bipTouche();
  afficherInvite();
}

void validerSaisie() {
  if (etat == SAISIE_USER) {
    if (userId.length() >= 4 && userId.length() <= 6) {
      bipTouche();
      etat = SAISIE_PASS;
      masquerDernierChiffre = true;
      afficherInvite();
    } else {
      afficherLCD("User invalide", "4 a 6 chiffres");
      bipErreur();
      delay(1100);
      afficherInvite();
    }
  } else if (etat == SAISIE_PASS) {
    envoyerDemandeAuth();
  }
}

void ajouterChiffre(char chiffre) {
  if (etat == SAISIE_USER) {
    if (userId.length() < 6) {
      userId += chiffre;
      bipTouche();
      afficherInvite();
    } else {
      bipLimite();
    }
  } else if (etat == SAISIE_PASS) {
    if (password.length() < 6) {
      password += chiffre;
      masquerDernierChiffre = false;
      tempsDerniereToucheMdp = millis();
      bipTouche();
      afficherInvite();
    } else {
      bipLimite();
    }
  }
}

void traiterTouche(char touche) {
  if (touche == '*') {
    supprimerUnCaractere();
  } else if (touche == 'C') {
    effacerChampActif();
  } else if (touche == 'D') {
    bipTouche();
    password = "";
    masquerDernierChiffre = true;
    etat = SAISIE_USER;
    afficherInvite();
  } else if (touche == '#') {
    validerSaisie();
  } else if (touche >= '0' && touche <= '9') {
    ajouterChiffre(touche);
  }
}

// --- FONCTIONS APPELEES DANS LOOP() ---
void gererCoffreDeverrouille() {
  // Etape 1 : Deverrouille, mais porte encore fermee
  if (!porteOuverte) {
    if (boutonPorteAppuye()) {
      porteOuverte = true;
      tempsOuverture = millis();
      bipTouche();
      afficherLCD("Coffre ouvert", "Btn pour fermer");
      return;
    }

    if (millis() - tempsDebarre >= DELAI_AUTO_VERROU) {
      verrouillerCoffre("Delai expire");
      return;
    }
  }
  // Etape 2 : Porte ouverte -> attend le 2e clic pour refermer
  else {
    if (boutonPorteAppuye()) {
      verrouillerCoffre("Porte refermee");
      return;
    }

    // Alerte si la porte reste ouverte plus de 15 secondes
    if (millis() - tempsOuverture >= DELAI_PORTE_OUVERTE) {
      if (!alerteActive) {
        alerteActive = true;
        tempsDernierBip = millis();
        afficherLCD("ALERTE SECURITE!", "Fermez le coffre");
      }

      if (millis() - tempsDernierBip >= 300) {
        tempsDernierBip = millis();
        etatClignotement = !etatClignotement;
        digitalWrite(PIN_LED, etatClignotement);
        if (etatClignotement) {
          tone(PIN_BUZZER, 2400);
        } else {
          noTone(PIN_BUZZER);
        }
      }
    }
  }
}

void masquerDernierChiffreMdp() {
  if (etat == SAISIE_PASS && !masquerDernierChiffre) {
    if (millis() - tempsDerniereToucheMdp >= 350) {
      masquerDernierChiffre = true;
      afficherInvite();
    }
  }
}

void gererClavier() {
  char touche = lireTouche();
  if (touche != '\0' && touche != derniereTouche) {
    derniereTouche = touche;
    traiterTouche(touche);
    delay(120);
  } else if (touche == '\0') {
    derniereTouche = '\0';
  }
}

// --- SETUP ET LOOP ---
void setup() {
  Serial.begin(115200);

  pinMode(PIN_PORTE, INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_LED, LOW);
  digitalWrite(PIN_BUZZER, LOW);

  initialiserServo();
  positionnerServo(ANGLE_VERROUILLE);

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();

  for (int c = 0; c < 4; c++) {
    pinMode(COLS[c], OUTPUT);
    digitalWrite(COLS[c], HIGH);
  }
  for (int r = 0; r < 4; r++) {
    pinMode(ROWS[r], INPUT_PULLUP);
  }

  setupBLE();
  afficherInvite();
  bipTouche();
}

void loop() {
  if (etat == DEVERROUILLE) {
    gererCoffreDeverrouille();
    return;
  }

  if (etat == ATTENTE_REPONSE) {
    delay(50);
    return;
  }

  masquerDernierChiffreMdp();
  gererClavier();
}