#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include "internet.h"
#include <ezTime.h>
#include <LiquidCrystal_I2C.h>
#include <Bounce2.h>

LiquidCrystal_I2C lcd(0x27, 20, 4);

#define LEDvm 4
#define LEDvd 19
#define LEDaz 18

Timezone brasil;

//=================================================BOTOES=============================================================

const int QTD_BOTOES = 2;
int pinoBotao[QTD_BOTOES] = {5, 23};
Bounce botoes[QTD_BOTOES];

//=================================================BANCO DE PERGUNTAS=================================================
// "correta" = posicao da alternativa certa (0 = A, 1 = B)
const char *bancoJson = R"rawliteral(
{
  "perguntas": [
    {"id": 1,  "pergunta": "Sol e estrela?",       "opcoes": ["Verdadeiro", "Falso"], "correta": 0},
    {"id": 2,  "pergunta": "Terra tem 2 luas",     "opcoes": ["Verdadeiro", "Falso"], "correta": 1},
    {"id": 3,  "pergunta": "Hexagono tem 6 lados", "opcoes": ["Verdadeiro", "Falso"], "correta": 0},
    {"id": 4,  "pergunta": "Lua tem luz propria",  "opcoes": ["Verdadeiro", "Falso"], "correta": 1},
    {"id": 5,  "pergunta": "Coracao: 4 camaras",   "opcoes": ["Verdadeiro", "Falso"], "correta": 0},
    {"id": 6,  "pergunta": "Sol nasce oeste?",     "opcoes": ["Verdadeiro", "Falso"], "correta": 1},
    {"id": 7,  "pergunta": "Gelo derrete 0 C",     "opcoes": ["Verdadeiro", "Falso"], "correta": 0},
    {"id": 8,  "pergunta": "Baleia e peixe?",      "opcoes": ["Verdadeiro", "Falso"], "correta": 1},
    {"id": 9,  "pergunta": "Ouro: simbolo Au",     "opcoes": ["Verdadeiro", "Falso"], "correta": 0},
    {"id": 10, "pergunta": "Deferido = concedido", "opcoes": ["Verdadeiro", "Falso"], "correta": 0}
  ]
}
)rawliteral";

JsonDocument perguntas;   // o banco fica aqui depois de lido no setup
int total = 0;            // quantas perguntas existem
bool jaSaiu[50];          // marca as perguntas ja feitas (ate 50)
int perguntaAtual = 0;

//=================================================ESTADOS============================================================

const int AGUARDANDO = 0;
const int PERGUNTA = 1;
const int ACERTO = 2;
const int BLOQUEADO = 3;
const int FIM = 4;
int estado = AGUARDANDO;

const unsigned long TEMPO_RESPOSTA = 10000;  // 10 segundos para responder
const unsigned long TEMPO_INTERVALO = 15000; // 15 segundos de espera entre perguntas
unsigned long marcoZero = 0;                 // quando o estado atual comecou
int restanteMostrado = -1;                   // contagem que esta no LCD (evita piscar a tela)

//=====================================================MQTT===========================================================

const char *NOME_DISPOSITIVO = "D1";              // "D2" no outro desarmador
const char *mqtt_server = "broker.emqx.io";
const int mqtt_port = 1883;
const char *mqtt_client_id = "bomba_esp_d1";      // um id DIFERENTE em cada ESP (ex.: _d2)
const char *mqtt_topic_sub = "esp_central";
const char *mqtt_topic_pub = "desarmadores";

WiFiClient espClient;
PubSubClient client(espClient);

//=============================================PROTOTIPOS DAS FUNCOES=================================================

void zerarPerguntasUsadas();
void sortearPergunta();
void mostrarPergunta();
void novaPergunta();
void registrarErro(const char *motivo);
void enviarResultado(String resultado);
void conectaMqtt();
void retornoMqtt(char *topic, byte *payload, unsigned int length);

//=================================================SETUP==============================================================

void setup()
{
  lcd.init();
  lcd.backlight();

  Serial.begin(115200);
  Serial.setTimeout(5000);

  pinMode(LEDvm, OUTPUT);
  pinMode(LEDvd, OUTPUT);
  pinMode(LEDaz, OUTPUT);
  digitalWrite(LEDaz, LOW); // garante que comeca apagado enquanto conecta

  lcd.setCursor(0, 1);
  lcd.print("Conectando...");

  conexaoWifi();

  // botoes
  for (int i = 0; i < QTD_BOTOES; i++)
  {
    botoes[i].attach(pinoBotao[i], INPUT_PULLUP);
    botoes[i].interval(50); // debounce de 50 ms
  }

  Serial.println("Sincronizando relogio via NTP...");
  waitForSync();                           // Aguarda obter o horario da internet
  brasil.setLocation("America/Sao_Paulo"); // Aplica o fuso de Sao Paulo / Brasil
  Serial.println("Relogio sincronizado!");

  // le o banco de perguntas (texto JSON) para dentro do documento 'perguntas'
  DeserializationError erroBanco = deserializeJson(perguntas, bancoJson);
  if (erroBanco)
  {
    Serial.print("Erro no banco de perguntas: ");
    Serial.println(erroBanco.c_str());
    lcd.setCursor(0, 1);
    lcd.print("Erro no banco");
  }
  total = perguntas["perguntas"].size();
  if (total > 50)
  {
    total = 50; // o vetor jaSaiu so comporta 50
  }
  zerarPerguntasUsadas();
  randomSeed(esp_random()); // muda o sorteio a cada vez que liga

  client.setServer(mqtt_server, mqtt_port);
  client.setCallback(retornoMqtt); // quando recebe mensagem de volta, executa a funcao retorno

  // Conecta ao MQTT antes de liberar o sistema
  conectaMqtt();

  // Acende LEDaz e aguarda o comando "start" da Central
  digitalWrite(LEDaz, HIGH);
  lcd.clear();
  lcd.setCursor(0, 1);
  lcd.print("Aguardando START");
}

//=====================================================LOOP=========================================================

void loop()
{
  reconexaoWifi();

  events();

  client.loop(); // fica verificando se teve retorno de algum canal
  if (!client.connected())
  {
    digitalWrite(LEDaz, LOW);  // apaga se perder conexao MQTT
    conectaMqtt();
    digitalWrite(LEDaz, HIGH); // acende de volta quando reconectar
  }

  unsigned long marcoAtual = millis();

  // atualiza os botoes a cada volta (o Bounce precisa disso)
  int apertado = -1; // -1 = ninguem apertou
  for (int i = 0; i < QTD_BOTOES; i++)
  {
    botoes[i].update();
    if (botoes[i].fell())
    {
      apertado = i; // 0 = A, 1 = B
    }
  }

  // So entra aqui depois que a Central enviar "start" (estado muda para PERGUNTA)
  if (estado == PERGUNTA)
  {
    unsigned long decorrido = marcoAtual - marcoZero;

    // 1. Verifica se o jogador apertou algum botao
    if (apertado != -1)
    {
      int correta = perguntas["perguntas"][perguntaAtual]["correta"];

      if (apertado == correta)
      {
        marcoZero = marcoAtual;
        restanteMostrado = -1;
        lcd.clear();
        lcd.setCursor(0, 1);
        enviarResultado("acertou");
        digitalWrite(LEDvd, HIGH);
        lcd.print("CERTO!");
        estado = ACERTO;
      }
      else
      {
        registrarErro("ERROU!");
      }
    }
    // 2. Se ninguem apertou, verifica se os 10 segundos acabaram
    else if (decorrido >= TEMPO_RESPOSTA)
    {
      registrarErro("TEMPO ESGOTADO!");
    }
    // 3. Atualiza o cronometro no canto inferior direito do LCD (colunas 17 a 19)
    else
    {
      int restante = (TEMPO_RESPOSTA - decorrido + 999) / 1000; // arredonda para cima (10s -> 1s)
      if (restante != restanteMostrado)
      {
        restanteMostrado = restante;
        lcd.setCursor(17, 3);
        if (restante < 10)
        {
          lcd.print(" "); // alinha o numero de 1 digito a direita
        }
        lcd.print(restante);
        lcd.print("s");
      }
    }
  }
  else if (estado == ACERTO || estado == BLOQUEADO)
  {
    unsigned long decorrido = marcoAtual - marcoZero;

    if (decorrido >= TEMPO_INTERVALO)
    {
      novaPergunta(); // apos 20s (acerto, erro ou tempo esgotado), sorteia a proxima
    }
    else
    {
      int restante = (TEMPO_INTERVALO - decorrido + 999) / 1000; // 20s -> 1s
      if (restante != restanteMostrado)
      {
        restanteMostrado = restante;
        lcd.setCursor(0, 2);
        lcd.print("Proxima em ");
        if (restante < 10)
        {
          lcd.print(" ");
        }
        lcd.print(restante);
        lcd.print("s ");
      }
    }
  }
}

//=============================================FUNCOES=========================================================

// BANCO DE PERGUNTAS -------------------------------------------------------------------------------------------

void zerarPerguntasUsadas()
{
  for (int i = 0; i < total; i++)
  {
    jaSaiu[i] = false;
  }
}

void sortearPergunta()
{
  // se todas ja sairam, recomeca o ciclo
  bool todasSairam = true;
  for (int i = 0; i < total; i++)
  {
    if (jaSaiu[i] == false)
    {
      todasSairam = false;
    }
  }
  if (todasSairam)
  {
    zerarPerguntasUsadas();
  }

  // sorteia ate achar uma que ainda nao saiu
  int n = random(total);
  while (jaSaiu[n] == true)
  {
    n = random(total);
  }
  jaSaiu[n] = true;
  perguntaAtual = n;
}

void mostrarPergunta()
{
  const char *texto = perguntas["perguntas"][perguntaAtual]["pergunta"];
  int qtdOpcoes = perguntas["perguntas"][perguntaAtual]["opcoes"].size();

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(texto);

  // alternativas nas linhas 2 e 3
  for (int i = 0; i < qtdOpcoes && i < 2; i++)
  {
    const char *opcao = perguntas["perguntas"][perguntaAtual]["opcoes"][i];
    lcd.setCursor(0, 2 + i);
    lcd.print((char)('A' + i));
    lcd.print(") ");
    lcd.print(opcao);
  }
}

void novaPergunta()
{
  digitalWrite(LEDvm, LOW);
  digitalWrite(LEDvd, LOW);
  sortearPergunta();
  mostrarPergunta();
  marcoZero = millis();  // inicia a contagem dos 10 segundos da pergunta
  restanteMostrado = -1; // forca desenhar "10s" imediatamente no canto
  estado = PERGUNTA;
}

void registrarErro(const char *motivo)
{
  marcoZero = millis();
  lcd.clear();
  lcd.setCursor(0, 1);
  enviarResultado("errou");
  digitalWrite(LEDvm, HIGH);
  lcd.print(motivo);
  restanteMostrado = -1; // forca desenhar a contagem do intervalo
  estado = BLOQUEADO;
}

// ENVIO MQTT ---------------------------------------------------------------------------------------------------

void enviarResultado(String resultado)
{
  JsonDocument envio;
  envio["disp"] = NOME_DISPOSITIVO;
  envio["msg"] = resultado;

  String saida;
  serializeJson(envio, saida); // transforma o JSON em texto

  client.publish(mqtt_topic_pub, saida.c_str());
  Serial.print("Enviado: ");
  Serial.println(saida);
}

// CONEXAO MQTT -------------------------------------------------------------------------------------------------

void conectaMqtt()
{
  while (!client.connected())
  {
    Serial.print("Conectando ao MQTT...");
    if (client.connect(mqtt_client_id))
    {
      Serial.println("conectado!");
      client.subscribe(mqtt_topic_sub); // passa a escutar o canal da central
    }
    else
    {
      Serial.print("falhou, codigo ");
      Serial.print(client.state());
      Serial.println(". Nova tentativa em 2 s");
      delay(2000);
    }
  }
}

// RECEBIMENTO MQTT --------------------------------------------------------------------------------------------

void retornoMqtt(char *topic, byte *payload, unsigned int length)
{
  Serial.print("Mensagem recebida em ");
  Serial.print(topic);
  Serial.print(": ");

  String msgRecebida = "";
  for (int i = 0; i < length; i++)
  {
    msgRecebida += (char)payload[i];
  }

  Serial.println(msgRecebida);

  JsonDocument pasta;

  DeserializationError erro = deserializeJson(pasta, msgRecebida);

  if (erro)
  {
    Serial.print("Erro ao verificar o JSON: ");
    Serial.println(erro.c_str());
    return;
  }

  // Acessar campos do JSON--------------------------------------------------------------------------------------
  const char *dispositivo = pasta["disp"];
  const char *msg = pasta["msg"];
  Serial.println("Dados decodificados");
  Serial.print("Esp: ");
  Serial.println(dispositivo);
  Serial.print("Mensagem: ");
  Serial.println(msg);
  Serial.println("-------------------------");

  if (msg == NULL)
  {
    return; // mensagem sem o campo "msg"
  }

  // O QUE FAZER COM CADA ORDEM DA CENTRAL ---------------------------------------------------------------------
  String ordem = msg;

  if (ordem == "start")
  {
    zerarPerguntasUsadas();
    novaPergunta(); // dispara a pergunta, zera marcoZero e inicia a contagem de 10s
  }
  else if (ordem == "fim_desarmada")
  {
    digitalWrite(LEDvm, LOW);
    digitalWrite(LEDvd, LOW);
    lcd.clear();
    lcd.setCursor(0, 1);
    lcd.print("BOMBA DESARMADA!");
    lcd.setCursor(0, 2);
    lcd.print("Pressione START");
    estado = FIM;
  }
  else if (ordem == "fim_explodiu")
  {
    digitalWrite(LEDvm, LOW);
    digitalWrite(LEDvd, LOW);
    lcd.clear();
    lcd.setCursor(0, 1);
    lcd.print("EXPLODIU!");
    lcd.setCursor(0, 2);
    lcd.print("Pressione START");
    estado = FIM;
  }
}