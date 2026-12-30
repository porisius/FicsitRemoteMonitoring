#include "FicsitRemoteMonitoring.h"

#include <atomic>
#include <sstream>

#include "Runtime/Core/Public/Logging/LogCategory.h"
#include "EngineUtils.h"
#include "FGPowerCircuit.h"
#include "FGRailroadSubsystem.h"
#include "FicsitRemoteMonitoringModule.h"
#include "Async/Async.h"
#include "FRM_Request.h"
#include "Inventory.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet/KismetStringLibrary.h"
#include "TimerManager.h"
#include "Endpoints/Factory/FactoryLibrary.h"
#include "Endpoints/Factory/Logistics.h"
#include "Endpoints/Factory/Support.h"
#include "Endpoints/Travel/Drones.h"
#include "Endpoints/Travel/Hypertubes.h"
#include "Endpoints/Travel/Trains.h"
#include "Endpoints/Travel/Vehicles.h"
#include "Endpoints/World/Communication.h"
#include "Endpoints/World/Environment.h"
#include "Endpoints/World/EventsLibrary.h"
#include "Endpoints/World/Inventory.h"
#include "Endpoints/World/PlayerLibrary.h"
#include "Endpoints/World/Research.h"
#include "Endpoints/World/Resources.h"
#include "Endpoints/World/Session.h"
#include "Engine/World.h"
#include "FGRecipe.h"
#include "FGSchematicManager.h"
#include "Libraries/Validation.h"
#include "Misc/FileHelper.h"
#include "Patching/NativeHookManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Misc/ScopeExit.h"

us_listen_socket_t* SocketListener;

// True while a uWS server thread is alive, from launch until app.run() returns.
std::atomic<bool> SocketRunning{false};

// The running server's event loop and app, set by the uWS thread for as long as
// app.run() is running. uSockets is not thread-safe: the game thread must not
// close sockets itself, it hands the close to the loop with Loop::defer().
static FCriticalSection GFRMServerLock;
static uWS::Loop* GFRMServerLoop = nullptr;
static uWS::App* GFRMServerApp = nullptr;

// Guards EndpointSubscribers. The uWS thread changes it (subscribe, unsubscribe,
// disconnect), the push thread reads which endpoints have subscribers, and the
// game thread clears it on stop. Sends themselves only happen on the uWS thread.
static FCriticalSection GFRMSubscribersLock;

// The subsystem actor that started the running server. Only that actor stops it,
// so an old session's actor being destroyed later can't shut down the server
// that the next session started.
static std::atomic<const AFicsitRemoteMonitoring*> GFRMServerOwner{nullptr};

// Set as soon as teardown begins, cleared when a server starts. Deliberately a
// file-scope atomic rather than a member: once teardown starts, the subsystem
// actor and the world are being destroyed, so the uWS worker thread cannot
// safely touch `this`, the World, or any UObject — not even to call IsValid(),
// which must dereference the object to read its flags. A dangling pointer is
// not null, so the IsValid() guards inside CallEndpoint() are reached and then
// fault. This flag is the only state a request handler can consult without
// dereferencing anything that may already be freed.
std::atomic<bool> GFRMShuttingDown{false};

// Shutdown barrier for uWS request handlers. Answers 503 and reports true when
// teardown has begun, so the caller returns before touching the subsystem, the
// world, or any other UObject. Touches nothing but the response socket, which
// uWS owns and keeps alive for the duration of the callback.
static bool FRMRejectIfShuttingDown(uWS::HttpResponse<false>* Res)
{
	if (!GFRMShuttingDown.load(std::memory_order_acquire))
	{
		return false;
	}

	if (Res)
	{
		Res->writeStatus("503 Service Unavailable");
		Res->end("{\"error\":\"Server is shutting down\"}");
	}

	return true;
}

// An endpoint call handed to the game thread by CallEndpoint(). Shared by both
// threads, so the waiting one can give up without leaving the task a dangling
// reference to its stack.
struct FFRMGameThreadCall
{
	TArray<TSharedPtr<FJsonValue>> JsonValues;
	int32 ErrorCode = 404;
	bool bSuccess = false;
	std::atomic<bool> bComplete{false};
	std::atomic<bool> bAbandoned{false};
};

AFicsitRemoteMonitoring* AFicsitRemoteMonitoring::Get(UWorld* WorldContext)
{
	for (TActorIterator<AFicsitRemoteMonitoring> It(WorldContext, StaticClass(), EActorIteratorFlags::AllActors); It; ++It) {
		AFicsitRemoteMonitoring* CurrentActor = *It;
		return CurrentActor;
	};

	return NULL;
}

AFicsitRemoteMonitoring::AFicsitRemoteMonitoring() : AModSubsystem()
{

}

AFicsitRemoteMonitoring::~AFicsitRemoteMonitoring()
{
	// Destructor ensures server is stopped if the actor is destroyed unexpectedly
	StopWebSocketServer();
}

void AFicsitRemoteMonitoring::BeginPlay()
{
	Super::BeginPlay();

	// Load FRM's API Endpoints
	InitAPIRegistry();

	// Warn once about schematics that unlock a recipe that isn't loaded (usually a
	// broken or missing mod). getSchematics/getRecipes skip those recipes silently.
	// Delayed so modded schematics are registered with the schematic manager first.
	FTimerHandle InvalidRecipeScanTimer;
	GetWorldTimerManager().SetTimer(InvalidRecipeScanTimer, this, &AFicsitRemoteMonitoring::LogInvalidSchematicRecipes, 10.0f, false);

	// Read the auth token ONCE here, on the game thread, and cache it in the
	// AuthenticationToken member. The uWS request handlers must not read config
	// per-request: that runs on the uWS worker thread and reaches GEngine, which
	// is unsafe while the engine is tearing down (observed SIGSEGV).
	const FString AuthToken = UFRMConfigManager::GetConfigOrDefault<FString>(TEXT("uWS.AuthenticationToken"), "");

	// Debug log to verify token retrieval -Porisius
	// UE_LOGFMT(LogHttpServer, Log, "DEBUG: AuthToken - {AuthToken}", *AuthToken);

	if (AuthToken.IsEmpty())
	{
		const FString GeneratedToken = GenerateAuthToken(32);
		if (!UFRMConfigManager::SetConfigFromInput(TEXT("uWS.AuthenticationToken"), GeneratedToken, false))
		{
			UE_LOG(LogTemp, Warning, TEXT("Failed to apply setting"));
			return;
		}

		AuthenticationToken = GeneratedToken;

		// Log the token that was actually generated. This previously logged
		// AuthToken, which is empty on this branch by definition.
		UE_LOG(LogTemp, Log, TEXT("Generated and saved new token: %s"), *GeneratedToken);
	}
	else
	{
		AuthenticationToken = AuthToken;
		UE_LOG(LogTemp, Log, TEXT("Token already exists."));
	}
	
	if (UFRMConfigManager::GetConfigOrDefault<bool>(TEXT("uWS.Autostart"), false))
	{
		StartWebSocketServer(true);
	}
	else
	{
		// Without this line a server with Autostart off logs nothing about the web
		// server at all, which is hard to tell apart from a broken install.
		UE_LOG(LogHttpServer, Log, TEXT("Web server not started: %s is off. Turn it on in Server Manager (or the server API's ApplyServerOptions) to start it now and on every load, or use /frm http start in chat."),
			*UFRMConfigManager::GetFullSettingName(TEXT("uWS.Autostart")));
	}

	// Start the web server / move it to a new port as soon as those settings change,
	// instead of only on the next save load.
	SubscribeToWebServerOptions();

	if (UFRMConfigManager::GetConfigOrDefault<bool>(TEXT("Serial.Autostart"), false))
	{
		InitSerialDevice();
	}

	// Register the callback to ensure WebSocket is stopped on crash/exit
	FCoreDelegates::OnExit.AddUObject(this, &AFicsitRemoteMonitoring::StopWebSocketServer);
}

void AFicsitRemoteMonitoring::LogInvalidSchematicRecipes()
{
	AFGSchematicManager* SchematicManager = AFGSchematicManager::Get(GetWorld());
	if (!IsValid(SchematicManager)) return;

	TArray<TSubclassOf<UFGSchematic>> Schematics;
	SchematicManager->GetAllSchematics(Schematics);

	int32 BadSchematics = 0;
	for (const TSubclassOf<UFGSchematic>& Schematic : Schematics) {
		if (!IsValid(Schematic)) continue;

		TArray<TSubclassOf<UFGRecipe>> Recipes;
		bool Purchased = false, HasUnlocks = false, LockedAny = false, LockedTutorial = false, LockedDependent = false, LockedPhase = false, Tutorial = false;
		SchematicToRecipes_BIE(this, Schematic, Recipes, Purchased, HasUnlocks, LockedAny, LockedTutorial, LockedDependent, LockedPhase, Tutorial);

		int32 Invalid = 0;
		for (const TSubclassOf<UFGRecipe>& Recipe : Recipes) {
			if (!IsValid(Recipe)) Invalid++;
		}

		if (Invalid > 0) {
			BadSchematics++;
			UE_LOG(LogFRMAPI, Warning, TEXT("Schematic %s (%s) unlocks %d recipe(s) that are not loaded. getSchematics and getRecipes will skip them."),
				*Schematic->GetName(), *Schematic->GetPathName(), Invalid);
		}
	}

	if (BadSchematics > 0) {
		UE_LOG(LogFRMAPI, Warning, TEXT("%d schematic(s) unlock recipes that are not loaded, usually a missing or broken mod. See the warnings above."), BadSchematics);
	}
}

void AFicsitRemoteMonitoring::StartWebSocketPushDataLoop()
{
	if (bHasRunningPushDataLoop) return;

	// Set before the thread starts, so a second subscribe arriving before the new
	// thread runs can't start a second loop.
	bHasRunningPushDataLoop = true;

	// Called with GFRMSubscribersLock held, which also guards PushDataLoop.
	// Capturing this is safe because StopWebSocketServer() waits for the thread.
	PushDataLoop = Async(EAsyncExecution::Thread, [this]()
	{
		UE_LOGFMT(LogHttpServer, Log, "Starting PushUpdatedData loop");
		while (SocketRunning && !bShouldStop)
		{
			const float PushCycle = UFRMConfigManager::GetConfigOrDefault<float>(TEXT("uWS.PushCycle"), 5.0f);

			PushUpdatedData();

			// Sleep in short steps: StopWebSocketServer() waits for this thread
			const double WakeTime = FPlatformTime::Seconds() + PushCycle;
			while (SocketRunning && !bShouldStop && FPlatformTime::Seconds() < WakeTime)
			{
				FPlatformProcess::Sleep(0.01f);
			}
		}
		UE_LOGFMT(LogHttpServer, Log, "Stopped PushUpdatedData loop");
		bHasRunningPushDataLoop = false;
	});
}

void AFicsitRemoteMonitoring::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// The user settings object outlives this actor (session reloads): stop listening first.
	UnsubscribeFromWebServerOptions();

	// Ensure the server is stopped during normal gameplay exit
	StopWebSocketServer();
	Super::EndPlay(EndPlayReason);
}

void AFicsitRemoteMonitoring::SubscribeToWebServerOptions()
{
	UFGGameUserSettings* UserSettings = UFGGameUserSettings::GetFGGameUserSettings();
	if (!UserSettings) return;

	WebServerOptionDelegate = FOnOptionUpdated::CreateUObject(this, &AFicsitRemoteMonitoring::OnWebServerOptionUpdated);
	UserSettings->SubscribeToOptionUpdate(UFRMConfigManager::GetFullSettingName(TEXT("uWS.Autostart")), WebServerOptionDelegate);
	UserSettings->SubscribeToOptionUpdate(UFRMConfigManager::GetFullSettingName(TEXT("uWS.Port")), WebServerOptionDelegate);
}

void AFicsitRemoteMonitoring::UnsubscribeFromWebServerOptions()
{
	if (!WebServerOptionDelegate.IsBound() || !GEngine) return;

	if (UFGGameUserSettings* UserSettings = UFGGameUserSettings::GetFGGameUserSettings())
	{
		UserSettings->UnsubscribeToOptionUpdate(UFRMConfigManager::GetFullSettingName(TEXT("uWS.Autostart")), WebServerOptionDelegate);
		UserSettings->UnsubscribeToOptionUpdate(UFRMConfigManager::GetFullSettingName(TEXT("uWS.Port")), WebServerOptionDelegate);
	}
	WebServerOptionDelegate.Unbind();
}

void AFicsitRemoteMonitoring::OnWebServerOptionUpdated(FString StrId, FVariant Value)
{
	const bool bServing = SocketRunning && !GFRMShuttingDown.load(std::memory_order_acquire);

	if (StrId == UFRMConfigManager::GetFullSettingName(TEXT("uWS.Autostart")))
	{
		// Turning it on starts the server now. Turning it off only affects the next
		// load: a server started with /frm http start keeps running.
		if (UFRMConfigManager::GetConfigOrDefault<bool>(TEXT("uWS.Autostart"), false) && !bServing)
		{
			UE_LOG(LogHttpServer, Log, TEXT("%s turned on: starting the web server."), *StrId);
			StartWebSocketServer(true);
		}
		return;
	}

	// uWS.Port: move a running server to the new port. A stopped one picks it up on start.
	const int32 NewPort = UFRMConfigManager::GetConfigOrDefault<int32>(TEXT("uWS.Port"), 8080);
	if (bServing && NewPort != WebServerPort)
	{
		UE_LOG(LogHttpServer, Log, TEXT("%s changed from %d to %d: restarting the web server."), *StrId, WebServerPort, NewPort);
		StopWebSocketServer();
		// Waits for the old server thread to finish (port released) before listening again.
		StartWebSocketServer(true);
	}
}

void AFicsitRemoteMonitoring::StopWebSocketServer()
{
	bShouldStop = true;

	// clear endpoint subscribers
	{
		FScopeLock SubscribersLock(&GFRMSubscribersLock);
		EndpointSubscribers.Empty();
	}

	// Only the actor that started the server stops it. Another instance (one that
	// never started it, or an old session's actor destroyed after the next session
	// started its own server) must leave the running server alone.
	const AFicsitRemoteMonitoring* ExpectedOwner = this;
	if (!GFRMServerOwner.compare_exchange_strong(ExpectedOwner, nullptr))
	{
		return;
	}

	// Raise the shutdown barrier FIRST, before anything is torn down, so any
	// request already inside the uWS worker thread bails out with 503 instead
	// of walking into a half-destroyed world. It stays raised until a new server
	// is launched, which only happens once this one's thread has finished.
	GFRMShuttingDown.store(true, std::memory_order_release);

	// Wait for the push thread, which uses this actor (#249). The barrier above makes
	// it leave CallEndpoint() even while its game thread task is queued behind us, and
	// stops ProcessClientRequest() from starting a new loop. Don't hold the lock while
	// waiting: the push thread takes it too.
	TFuture<void> StoppingPushDataLoop;
	{
		FScopeLock SubscribersLock(&GFRMSubscribersLock);
		StoppingPushDataLoop = MoveTemp(PushDataLoop);
	}
	if (StoppingPushDataLoop.IsValid() && !StoppingPushDataLoop.WaitFor(FTimespan::FromSeconds(10)))
	{
		UE_LOG(LogHttpServer, Error, TEXT("The PushUpdatedData loop did not stop within 10 seconds."));
	}

    // Signal the WebSocket server to stop
    if (WebServer.IsValid())
    {
        WebServer.Reset();
    }

	// Close the listener and every HTTP and WebSocket connection on the server's
	// own thread. Closing them from here races the uWS loop, and leaves keep-alive
	// connections open: those keep app.run() going, so the old thread would keep
	// serving requests with handlers bound to this (soon destroyed) actor.
	{
		FScopeLock Lock(&GFRMServerLock);
		if (GFRMServerLoop && GFRMServerApp)
		{
			UE_LOGFMT(LogHttpServer, Log, "Stopping uWS server and closing all connections");
			uWS::App* App = GFRMServerApp;
			GFRMServerLoop->defer([App]() { App->close(); });
		}
	}

	SocketListener = nullptr;
	ConnectedClients.Empty();
}

FArduinoConfig AFicsitRemoteMonitoring::GetSerialConfig()
{
	FArduinoConfig Config;
	
	Config.AutoStart = UFRMConfigManager::GetConfigOrDefault<bool>("Serial.AutoStart", false);
	Config.BaudRate = UFRMConfigManager::GetConfigOrDefault<int32>("Serial.BaudRate", 9600);
	Config.RS232_Port = UFRMConfigManager::GetConfigOrDefault<FString>("Serial.Port", "COM3");
	Config.SerialDelay = UFRMConfigManager::GetConfigOrDefault<float>("Serial.SerialDelay", 0.5);
	Config.SerialStack = UFRMConfigManager::GetConfigOrDefault<int32>("Serial.AutoStart", 4098);
		
	return Config;
}

void AFicsitRemoteMonitoring::StartWebSocketServer(bool bSkipIfRunning)
{
    UE_LOGFMT(LogHttpServer, Log, "Initializing WebSocket Service");

    if (SocketRunning)
    {
	    // A server that is still serving (not stopped) is a live one: nothing to do.
	    if (bSkipIfRunning && !GFRMShuttingDown.load(std::memory_order_acquire))
    	{
	    	UE_LOG(LogHttpServer, Log, TEXT("Websocket Thread is already running. Stop start process."));

	    	return;
    	}

        // A stopped server whose thread hasn't finished yet, e.g. the previous
        // session's after a session reload. Wait for it: the port is still bound,
        // and lowering the barrier now would let its handlers reach freed objects.
        UE_LOG(LogHttpServer, Log, TEXT("Old Websocket Thread is still running, try again in 1 second..."));

        TWeakObjectPtr<AFicsitRemoteMonitoring> WeakThis(this);
        AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [WeakThis, bSkipIfRunning]()
        {
            // Sleep for the specified delay
            FPlatformProcess::Sleep(1.0f);

            // Then switch back to the game thread to run the task
            AsyncTask(ENamedThreads::GameThread, [WeakThis, bSkipIfRunning]()
            {
                if (AFicsitRemoteMonitoring* Self = WeakThis.Get())
                {
                    Self->StartWebSocketServer(bSkipIfRunning);
                }
            });
        });
        return;
    }

	// Lower the shutdown barrier: a previous StopWebSocketServer() raised it, and
	// without this a server restarted in the same session (e.g. `/frm http start`
	// after a stop) would answer 503 to every request forever. Only done here, once
	// the previous server thread has finished.
	GFRMShuttingDown.store(false, std::memory_order_release);
	GFRMServerOwner.store(this);
	SocketRunning = true;

	// Read on the game thread; the server thread uses this copy.
	WebServerPort = UFRMConfigManager::GetConfigOrDefault<int32>(TEXT("uWS.Port"), 8080);

        // WebSocket server logic runs in a separate thread
        WebServer = Async(EAsyncExecution::Thread, [this, port = WebServerPort]() {
            try {
                auto app = uWS::App();
                auto World = GetWorld();

            	const FString Root = UFRMConfigManager::GetConfigOrDefault<FString>(TEXT("uWS.Root"), "");            	

                FString ModPath = FPaths::ProjectModsDir() + "GameFeatures/FicsitRemoteMonitoring/";
                FString IconsPath = ModPath + "Icons";
                FString UIPath;

                if (Root.IsEmpty()) {
                    UIPath = ModPath + "www";
                }
                else
                {
                    UIPath = Root;
                };

                // Define WebSocket behavior
                uWS::App::WebSocketBehavior<FWebSocketUserData> wsBehavior;

                wsBehavior.compression = uWS::SHARED_COMPRESSOR;

                // Close handler (for when a client disconnects)
                // The WebSocket callbacks touch this actor. Once stopping has begun it may
                // already be destroyed (stopping closes every client, which calls close).
                wsBehavior.close = [this](uWS::WebSocket<false, true, FWebSocketUserData>* ws, int code, std::string_view message) {
                    if (GFRMShuttingDown.load(std::memory_order_acquire)) return;
                    ConnectedClients.Remove(ws);
                    UE_LOG(LogHttpServer, Log, TEXT("Client Disconnected. Remaining connections: %d"), ConnectedClients.Num());
                    OnClientDisconnected(ws, code, message);  // Ensure this signature matches
                };

                // Message handler (for when a client sends a message)
                wsBehavior.message = [this](uWS::WebSocket<false, true, FWebSocketUserData>* ws, std::string_view message, uWS::OpCode opCode) {
                    if (GFRMShuttingDown.load(std::memory_order_acquire)) return;
                    OnMessageReceived(ws, message, opCode);  // Make sure this signature matches
                };

                wsBehavior.open = [this](uWS::WebSocket<false, true, FWebSocketUserData>* ws)
                {
                    if (GFRMShuttingDown.load(std::memory_order_acquire)) return;
                    ConnectedClients.Add(ws);
                    UE_LOG(LogHttpServer, Log, TEXT("Client Disconnected. Connections: %d"), ConnectedClients.Num());
                };

                app.get("/getCoffee", [this](auto* res, auto* req) {
                    if (!res || !req) {
                        UE_LOG(LogHttpServer, Error, TEXT("Invalid request or response pointer!"));
                        return;
                    }

                    FString noCoffee = TEXT("Error getting coffee, coffee cup, or red solo cup: (418) I'm a teapot."
                        "#PraiseAlpaca"
                        "#BlameSimon");

                    // Set CORS headers
                    res->writeStatus("418 I'm a teapot");
                    res->writeHeader("Access-Control-Allow-Methods", "GET, POST");
                    res->writeHeader("Access-Control-Allow-Headers", "Content-Type");
                    UFRM_RequestLibrary::AddResponseHeaders(res, false);

                    res->end(TCHAR_TO_UTF8(*noCoffee));
                });

                app.get("/", [](auto* res, auto* req) {
                    res->writeStatus("301 Moved Permanently")->writeHeader("Location", "/index.html")->end();
                });

                /* This exists incase the root is redirected from default */
                app.get("/Icons/*", [this, IconsPath](auto* res, auto* req) {

                    std::string url(req->getUrl().begin(), req->getUrl().end());

                    // Remove initial '/Icons/'
                    FString RelativePath = FString(url.c_str()).Mid(7);
                    FString FilePath = FPaths::Combine(IconsPath, RelativePath);

                    //UE_LOG(LogHttpServer, Log, TEXT("Request RelativePath: %s"), *RelativePath);
                    //UE_LOG(LogHttpServer, Log, TEXT("Request FilePath: %s"), *FilePath);

                    if (!res || !req) {
                        UE_LOG(LogHttpServer, Error, TEXT("Invalid request or response pointer!"));
                        return;
                    }

                    if (FPaths::FileExists(FilePath)) {
                        HandleGetRequest(res, req, FilePath);
                    	return;
                    }

                	UFRM_RequestLibrary::SendErrorJson(res, "404 Not Found", "");
                });

                app.get("/api/:APIEndpoint", [this, World](auto* res, auto* req) {
                    if (FRMRejectIfShuttingDown(res)) return;
                    std::string url(req->getParameter("APIEndpoint"));
                    FString Endpoint = FString(url.c_str());

                    // Log the request URL
                    //UE_LOGFMT(LogHttpServer, Log, "Request URL: {0}", Endpoint);

                	const FString AuthToken = AuthenticationToken;

                	FRequestData RequestData;
                	RequestData.bIsAuthorized = IsAuthorizedRequest(req, AuthToken);
                    HandleApiRequest(World, res, std::string(req->getQuery().begin(), req->getQuery().end()), Endpoint, RequestData);
                });

            	app.options("/*", [this, World](auto* res, uWS::HttpRequest* req)
            	{
            		UFRM_RequestLibrary::AddResponseHeaders(res, false);
            		res->writeHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
            			->writeHeader("Access-Control-Allow-Headers", "Content-Type, X-FRM-Authorization");
            		res->end();
            	});
            	
            	app.post("/*", [this, World](auto* res, uWS::HttpRequest* req)
            	{
            		if (FRMRejectIfShuttingDown(res)) return;
		            const std::string URL(req->getUrl().begin(), req->getUrl().end());
					FString RelativePath = FString(URL.c_str()).Mid(1);

            		// req is only valid inside this handler, but onData can run later (when the body arrives in its own
            		// packet), so read what's needed from it now
            		const std::string QueryString(req->getQuery().begin(), req->getQuery().end());
            		const bool bIsAuthorized = IsAuthorizedRequest(req, AuthenticationToken);
            		const std::shared_ptr<std::string> Body = std::make_shared<std::string>();

            		res->onData([this, res, World, RelativePath, QueryString, bIsAuthorized, Body](const std::string_view data, const bool bLast)
            		{
            			// the body can come in several chunks; parse it once the last one is in
            			Body->append(data.data(), data.size());
            			if (!bLast) return;

            			if (FRMRejectIfShuttingDown(res)) return;
			            try
			            {
				            // The body is UTF-8; FString(const char*) would widen each byte on its own (Latin-1) and garble non-ASCII text
				            const FUTF8ToTCHAR PostData(Body->data(), Body->size());
				            const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(FString(PostData.Length(), PostData.Get()));
			            	TSharedPtr<FJsonValue> JsonValue;

			            	if (!FJsonSerializer::Deserialize(Reader, JsonValue) || !JsonValue.IsValid())
			            	{
			            		UE_LOG(LogHttpServer, Error, TEXT("Invalid JSON or failed to deserialize"));
			            		return UFRM_RequestLibrary::SendErrorMessage(res, "400 Bad Request", FString("Invalid Request Body"));
			            	}

			            	FRequestData RequestData;
			            	RequestData.Method = "POST";
			            	RequestData.bIsAuthorized = bIsAuthorized;
			            	
			            	if (JsonValue->Type == EJson::Array)
			            	{
			            		RequestData.Body = JsonValue->AsArray();
							}
			            	else if (JsonValue->Type == EJson::Object)
			            	{
			            		RequestData.Body.Add(JsonValue);
							}
			            	else
			            	{
			            		UE_LOG(LogHttpServer, Error, TEXT("Invalid JSON Array or Object"));
			            		return UFRM_RequestLibrary::SendErrorMessage(res, "400 Bad Request", FString("Invalid Request Body"));
			            	}

			            	HandleApiRequest(World, res, QueryString, RelativePath, RequestData);
			            }
			            catch (const std::exception& e)
			            {
			            	UE_LOG(LogHttpServer, Error, TEXT("Request Exception: %s"), *FString(e.what()));
			            	UFRM_RequestLibrary::SendErrorMessage(res, "400 Bad Request", FString("Invalid Request Body"));
			            }
            		});

            		res->onAborted([]() {});
            	});

                app.get("/*", [this, UIPath, World](auto* res, uWS::HttpRequest* req) {
                    if (FRMRejectIfShuttingDown(res)) return;
                    if (!res) return;

                    std::string url(req->getUrl().begin(), req->getUrl().end());

                	const FString AuthToken = AuthenticationToken;
                    
                    bool bFileExists = false;
                    // Remove initial '/'
                    FString RelativePath = FString(url.c_str()).Mid(1);
                    FString FilePath = FPaths::Combine(UIPath, RelativePath);
                    FString FileContent;

                	/* Retaining until log levels are created or debugging required
                    UE_LOG(LogHttpServer, Log, TEXT("Request RelativePath/FilePath: %s %s"), *RelativePath, *FilePath);
					*/
                	
                    if (FPaths::FileExists(FilePath)) {
                        bFileExists = true;
                    }
                    else if (FPaths::FileExists(FilePath + ".html")) {
                        FilePath = FilePath + ".html";
                        bFileExists = true;
                    }

                    if (bFileExists) {
                        HandleGetRequest(res, req, FilePath);
                    }
                    else {
                    	FRequestData RequestData;
                    	RequestData.bIsAuthorized = IsAuthorizedRequest(req, AuthToken);
                        HandleApiRequest(World, res, std::string(req->getQuery().begin(), req->getQuery().end()), RelativePath, RequestData);
                    }
                });

                app.ws<FWebSocketUserData>("/*", std::move(wsBehavior));

                app.listen(port, [this, port](us_listen_socket_t* token) {

                    UE_LOG(LogHttpServer, Warning, TEXT("Attempting to listen on port %d"), port);

                	FString Reason;
                	if (!UFRMValidation::IsTcpPortAvailable(port, Reason))
                	{
                		UE_LOG(LogHttpServer, Error, TEXT("Port %d unavailable: %s"), port, *Reason);
                	}
                	else if (token) {
                        SocketListener = token;
                        UE_LOGFMT(LogHttpServer, Warning, "Listening on port {port}", port);

                    	SocketRunning = true;
                    	bShouldStop = false;
                    }
                    else {
                        UE_LOGFMT(LogHttpServer, Error, "Failed to listen on port {port}", port);
                    }
                });

                // Let StopWebSocketServer() reach this loop; unregistered before app is destroyed.
                {
                    FScopeLock Lock(&GFRMServerLock);
                    GFRMServerLoop = uWS::Loop::get();
                    GFRMServerApp = &app;
                }
                ON_SCOPE_EXIT
                {
                    FScopeLock Lock(&GFRMServerLock);
                    GFRMServerLoop = nullptr;
                    GFRMServerApp = nullptr;
                };

                // A stop requested before the loop was registered had nothing to close.
                if (GFRMShuttingDown.load(std::memory_order_acquire))
                {
                    app.close();
                }

                app.run();

                UE_LOG(LogHttpServer, Log, TEXT("WebSocket Server Thread finished."));
            } catch (const std::exception& e) {
                UE_LOG(LogHttpServer, Error, TEXT("WebSocket Server Exception: %s"), *FString(e.what()));
            } catch (...) {
                UE_LOG(LogHttpServer, Error, TEXT("Unknown Exception in WebSocket Server"));
            }

            SocketRunning = false;
        });

}

std::string UrlDecode(const std::string &Value) {
	std::ostringstream Decoded;
	for (size_t i = 0; i < Value.length(); ++i) {
		if (Value[i] == '%') {
			std::istringstream HexStream(Value.substr(i + 1, 2));
			if (int HexValue; HexStream >> std::hex >> HexValue) {
				Decoded << static_cast<char>(HexValue);
				i += 2;
			} else {
				Decoded << '%'; // Invalid hex sequence
			}
		} else if (Value[i] == '+') {
			Decoded << ' ';
		} else {
			Decoded << Value[i];
		}
	}
	return Decoded.str();
}

std::unordered_map<std::string, std::string> ParseQueryString(const std::string& Query) {
	std::unordered_map<std::string, std::string> QueryPairs;
	std::istringstream QueryStream(Query);
	std::string Pair;
    
	while (std::getline(QueryStream, Pair, '&')) {
		const auto DelimiterPos = Pair.find('=');
		if (DelimiterPos == std::string::npos) continue; // Skip if there's no '=' character

		std::string Key = Pair.substr(0, DelimiterPos);
		std::string Value = Pair.substr(DelimiterPos + 1);
		QueryPairs[UrlDecode(Key)] = UrlDecode(Value);
	}
    
	return QueryPairs;
}

void AFicsitRemoteMonitoring::OnClientDisconnected(uWS::WebSocket<false, true, FWebSocketUserData>* ws, int code, std::string_view message) {
    // Remove the client from all endpoint subscriptions
    FScopeLock SubscribersLock(&GFRMSubscribersLock);
    for (auto& Elem : EndpointSubscribers) {
        Elem.Value.Remove(ws);
    }
}

void AFicsitRemoteMonitoring::OnMessageReceived(uWS::WebSocket<false, true, FWebSocketUserData>* ws, std::string_view message, uWS::OpCode opCode) {

	FString MessageContent = FString(message.data()).Left(message.size());

	// Parse JSON message from the client
	TSharedPtr<FJsonObject> JsonRequest;
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(MessageContent);

	if (FJsonSerializer::Deserialize(Reader, JsonRequest) && JsonRequest.IsValid())
	{
		this->ProcessClientRequest(ws, JsonRequest);
	}
	else
	{
		UE_LOG(LogHttpServer, Error, TEXT("Failed to parse client message: %s"), *MessageContent);
	}
}

void AFicsitRemoteMonitoring::ProcessClientRequest(uWS::WebSocket<false, true, FWebSocketUserData>* ws, const TSharedPtr<FJsonObject>& JsonRequest)
{
    FString Action = JsonRequest->GetStringField(TEXT("action"));
    const TArray<TSharedPtr<FJsonValue>>* EndpointsArray;
    FString Endpoint;

    FScopeLock SubscribersLock(&GFRMSubscribersLock);

    // Checked under the lock: StopWebSocketServer() may have run since the message handler checked
    if (GFRMShuttingDown.load(std::memory_order_acquire)) return;

    if (JsonRequest->TryGetArrayField(TEXT("endpoints"), EndpointsArray))
    {
        for (const TSharedPtr<FJsonValue>& EndpointValue : *EndpointsArray)
        {
            Endpoint = EndpointValue->AsString();

            if (Action == "subscribe")
            {
            	
                if (!EndpointSubscribers.Contains(Endpoint)) {
                    EndpointSubscribers.Add(Endpoint, TSet<uWS::WebSocket<false, true, FWebSocketUserData>*>());
                }

				if (!bHasRunningPushDataLoop) {
					StartWebSocketPushDataLoop();
				}

                EndpointSubscribers[Endpoint].Add(ws);

                UE_LOG(LogHttpServer, Warning, TEXT("Client subscribed to endpoint: %s"), *Endpoint);
            }
            else if (Action == "unsubscribe" && EndpointSubscribers.Contains(Endpoint))
            {
                EndpointSubscribers[Endpoint].Remove(ws);
                UE_LOG(LogHttpServer, Warning, TEXT("Client unsubscribed from endpoint: %s"), *Endpoint);
            }
        }
    }
    else if (JsonRequest->TryGetStringField(TEXT("endpoints"), Endpoint)) {

        if (Action == "subscribe")
        {
            if (!EndpointSubscribers.Contains(Endpoint)) {
                EndpointSubscribers.Add(Endpoint, TSet<uWS::WebSocket<false, true, FWebSocketUserData>*>());
            }

			if (!bHasRunningPushDataLoop) {
				StartWebSocketPushDataLoop();
			}

            EndpointSubscribers[Endpoint].Add(ws);

            UE_LOG(LogHttpServer, Warning, TEXT("Client subscribed to endpoint: %s"), *Endpoint);
        }
        else if (Action == "unsubscribe" && EndpointSubscribers.Contains(Endpoint))
        {
            EndpointSubscribers[Endpoint].Remove(ws);
            UE_LOG(LogHttpServer, Warning, TEXT("Client unsubscribed from endpoint: %s"), *Endpoint);
        }
    }
}

void AFicsitRemoteMonitoring::PushUpdatedData() {

	// Runs on the push thread. uWS is single-threaded: a send() from here races the
	// uWS thread over the loop's cork buffer (abort in AsyncSocket::cork(), or
	// "Cork buffer must not be held across event loop iterations") and can write to
	// a socket the uWS thread is closing. So only the data is built here; each send
	// is handed to the uWS thread with Loop::defer().
	TArray<FString> Endpoints;
	{
		FScopeLock SubscribersLock(&GFRMSubscribersLock);
		for (const auto& Elem : EndpointSubscribers) {
			if (Elem.Value.Num() > 0) {
				Endpoints.Add(Elem.Key);
			}
		}
	}

	for (const FString& Endpoint : Endpoints) {
		if (GFRMShuttingDown.load(std::memory_order_acquire)) {
			return;
		}

		bool bSuccess = false;
		int32 ErrorCode = 404;

		FRequestData RequestData = FRequestData();
		RequestData.bIsAuthorized = true;

		FString Json;

		this->HandleEndpoint(Endpoint, RequestData, bSuccess, ErrorCode, Json, EInterfaceType::Socket);

		const FTCHARToUTF8 Converted(*Json);
		std::string Payload(Converted.Get(), Converted.Length());

		FScopeLock ServerLock(&GFRMServerLock);
		if (!GFRMServerLoop) {
			return;
		}

		GFRMServerLoop->defer([this, Endpoint, Payload = std::move(Payload)]() {
			// Stopping raises this before it closes the server; this actor may be gone after that.
			// Checked under the lock, which StopWebSocketServer() takes after raising it.
			FScopeLock SubscribersLock(&GFRMSubscribersLock);
			if (GFRMShuttingDown.load(std::memory_order_acquire)) {
				return;
			}

			// Look the subscribers up now, on the uWS thread: a client that disconnected
			// since the data was built has been removed, so its socket is never touched.
			const TSet<uWS::WebSocket<false, true, FWebSocketUserData>*>* Subscribers = EndpointSubscribers.Find(Endpoint);
			if (!Subscribers) {
				return;
			}

			// A send can close its own socket (too much backpressure), and the close
			// handler removes it from the set, so iterate over a copy.
			const TArray<uWS::WebSocket<false, true, FWebSocketUserData>*> Clients = Subscribers->Array();
			for (uWS::WebSocket<false, true, FWebSocketUserData>* Client : Clients) {
				const TSet<uWS::WebSocket<false, true, FWebSocketUserData>*>* Current = EndpointSubscribers.Find(Endpoint);
				if (Current && Current->Contains(Client)) {
					Client->send(Payload, uWS::OpCode::TEXT);
				}
			}
		});
	}
}

void AFicsitRemoteMonitoring::HandleGetRequest(uWS::HttpResponse<false>* res, uWS::HttpRequest* req, FString FilePath)
{
    bool IsBinary = false; // to flag non-text files (e.g., images)

    // Determine the MIME type based on file extension
    FString Extension = FPaths::GetExtension(FilePath).ToLower();
    FString ContentType;

    if (Extension == "js") {
        ContentType = "application/javascript";
    }
    else if (Extension == "css") {
        ContentType = "text/css";
    }
    else if (Extension == "html" || Extension == "htm") {
        ContentType = "text/html";
    }
    else if (Extension == "png") {
        ContentType = "image/png";
        IsBinary = true;
    }
    else if (Extension == "jpg" || Extension == "jpeg") {
        ContentType = "image/jpeg";
        IsBinary = true;
    }
    else if (Extension == "gif") {
        ContentType = "image/gif";
        IsBinary = true;
    }
    else if (Extension == "avif") {
    	ContentType = "image/avif";
    	IsBinary = true;
    }
    else if (Extension == "woff2") {
    	ContentType = "font/woff2";
    	IsBinary = true;
    }
    else {
        ContentType = "text/plain";  // Default to plain text for unknown files
    }

    bool FileLoaded;
    if (IsBinary) {
        // For binary files like images, we need to use LoadFileToArray
        TArray<uint8> BinaryContent;
        FileLoaded = FFileHelper::LoadFileToArray(BinaryContent, *FilePath);

        if (FileLoaded) {
            std::string contentLength = std::to_string(BinaryContent.Num());

            //UE_LOG(LogHttpServer, Log, TEXT("Binary File Found Returning: %s"), *FilePath);

            res->writeHeader("Content-Type", TCHAR_TO_UTF8(*ContentType));
            UFRM_RequestLibrary::AddResponseHeaders(res, false);
            res->write(std::string_view((char*)BinaryContent.GetData(), BinaryContent.Num()));
            res->end();
        }
    }
    else {
        FString FileContent;
        // Text-based files like HTML, CSS, JS
        FileLoaded = FFileHelper::LoadFileToString(FileContent, *FilePath);
        if (FileLoaded) {
            //UE_LOG(LogHttpServer, Log, TEXT("File Found Returning: %s"), *FilePath);

            res->writeHeader("Content-Type", TCHAR_TO_UTF8(*ContentType));
            UFRM_RequestLibrary::AddResponseHeaders(res, false);
            res->end(TCHAR_TO_UTF8(*FileContent));
        }
    }

    if (!FileLoaded) {
        UE_LOG(LogHttpServer, Error, TEXT("Failed to load file: %s"), *FilePath);
    	UFRM_RequestLibrary::SendErrorMessage(res, "500 Internal Server Error", "Failed to load file.");
    }
}

bool AFicsitRemoteMonitoring::IsAuthorizedRequest(uWS::HttpRequest* req, FString RequiredToken)
{
	const std::string_view Header = req->getHeader("x-frm-authorization");
	const FString AuthorizationHeader = FString(Header.data()).Left(Header.size());
	if (AuthorizationHeader.IsEmpty()) return false;

	return AuthorizationHeader == RequiredToken;
}

FString AFicsitRemoteMonitoring::GenerateAuthToken(const int32 Length)
{
	const FString Characters = TEXT("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
	const int32 CharactersCount = Characters.Len();

	FString RandomString{};
	for (int32 i = 0; i < Length; ++i)
	{
		RandomString.AppendChar(Characters[FMath::RandRange(0, CharactersCount - 1)]);
	}

	return RandomString;
}

void AFicsitRemoteMonitoring::HandleApiRequest(UObject* World, uWS::HttpResponse<false>* res, const std::string& QueryString, FString Endpoint, FRequestData RequestData)
{
	// Parse all query parameters
	const auto QueryParams = ParseQueryString(QueryString);

	TMap<FString, FString> RequestQueryParams = TMap<FString, FString>();
	// Iterate through all query parameters and log them
	for (const auto& Param : QueryParams) {
		FString Key(Param.first.c_str());
		FString Value(Param.second.c_str());

		RequestQueryParams.Add(*Key, *Value);
	}

	RequestData.QueryParams = RequestQueryParams;
	
    bool bSuccess = false;
	int32 ErrorCode = 404;
	FString OutJson;

	this->HandleEndpoint(Endpoint, RequestData, bSuccess, ErrorCode, OutJson, EInterfaceType::Web);

    if (bSuccess) {
        //UE_LOGFMT(LogHttpServer, Log, "API Found Returning: {Endpoint}", Endpoint);
        UFRM_RequestLibrary::AddResponseHeaders(res, true);
        res->end(TCHAR_TO_UTF8(*OutJson));
    	return;
    }

    switch (ErrorCode)
    {
    case 401:
	    UFRM_RequestLibrary::SendErrorJson(res, "401 Unauthorized", OutJson);
	    break;
    case 404:
	    UE_LOGFMT(LogHttpServer, Log, "API Not Found: {Endpoint}", Endpoint);
	    UFRM_RequestLibrary::SendErrorJson(res, "404 Not Found", OutJson);
	    break;
    case 405:
	    UFRM_RequestLibrary::SendErrorJson(res, "405 Method Not Allowed", OutJson);
	    break;
    default:
	    UE_LOGFMT(LogHttpServer, Log, "Unknown Error {Endpoint} {ErrorCode}", Endpoint, ErrorCode);
	    UFRM_RequestLibrary::SendErrorJson(res, "500 Internal Server Error", OutJson);
    }
}

void AFicsitRemoteMonitoring::InitAPIRegistry()
{
	//Registering Endpoints: API Name, bRequireGameThread, FunctionPtr
	RegisterEndpoint(FAPIEndpoint("GET", "getArtifacts", &UResearch::getArtifacts).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getAssembler", &UFactoryLibrary::getAssembler));
	RegisterEndpoint(FAPIEndpoint("GET", "getBelts", &ULogistics::getBelts));
	RegisterEndpoint(FAPIEndpoint("GET", "getLifts", &ULogistics::getLifts));
	RegisterEndpoint(FAPIEndpoint("GET", "getElevators", &USupport::getElevators));
	RegisterEndpoint(FAPIEndpoint("GET", "getBiomassGenerator", &UPower::getBiomassGenerator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getBlender", &UFactoryLibrary::getBlender));
	RegisterEndpoint(FAPIEndpoint("GET", "getCables", &UPower::getCables));
	RegisterEndpoint(FAPIEndpoint("GET", "getPowerPoles", &UPower::getPowerPoles).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getCloudInv", &UInventory::getCloudInv));
	RegisterEndpoint(FAPIEndpoint("GET", "getCoalGenerator", &UPower::getCoalGenerator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getConstructor", &UFactoryLibrary::getConstructor));
	RegisterEndpoint(FAPIEndpoint("GET", "getConverter", &UFactoryLibrary::getConverter));
	RegisterEndpoint(FAPIEndpoint("GET", "getCrateInv", &UInventory::getCrateInv).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getDoggo", &UPlayerLibrary::getDoggo).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getDrone", &UDrones::getDrone).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getDroneStation", &UDrones::getDroneStation));
	RegisterEndpoint(FAPIEndpoint("GET", "getDropPod", &UResources::getDropPod).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getEncoder", &UFactoryLibrary::getEncoder));
	RegisterEndpoint(FAPIEndpoint("GET", "getExplorationSink", &USession::getExplorationSink));
	RegisterEndpoint(FAPIEndpoint("GET", "getExplorer", &UVehicles::getExplorer).RequiresGameThread());
	// RequiresGameThread: calls AFGBuildableFactory::GetProductivity(), which
	// check()s IsInGameThread() and crashes when served off the uWS event loop.
	RegisterEndpoint(FAPIEndpoint("GET", "getExtractor", &UResources::getExtractor).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getFactoryCart", &UVehicles::getFactoryCart).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getFoundry", &UFactoryLibrary::getFoundry));
	// RequiresGameThread: same GetProductivity() game-thread check as getExtractor.
	RegisterEndpoint(FAPIEndpoint("GET", "getFluidBuffer", &UInventory::getFluidBuffer));
	RegisterEndpoint(FAPIEndpoint("GET", "getFrackingActivator", &UResources::getFrackingActivator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getFuelGenerator", &UPower::getFuelGenerator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getGeothermalGenerator", &UPower::getGeothermalGenerator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getHazards", &UEnvironment::getHazards).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getHUBTerminal", &USupport::getHubTerminal).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getHyperEntrance", &UHypertubes::getHyperEntrance));
	RegisterEndpoint(FAPIEndpoint("GET", "getHypertube", &UHypertubes::getHypertube));
	RegisterEndpoint(FAPIEndpoint("GET", "getHyperJunctions", &UHypertubes::getHyperJunctions));
	RegisterEndpoint(FAPIEndpoint("GET", "getManufacturer", &UFactoryLibrary::getManufacturer));
	RegisterEndpoint(FAPIEndpoint("GET", "getMapMarkers", &USession::getMapMarkers));
	RegisterEndpoint(FAPIEndpoint("GET", "getModList", &USession::getModList));
	RegisterEndpoint(FAPIEndpoint("GET", "getNuclearGenerator", &UPower::getNuclearGenerator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getPackager", &UFactoryLibrary::getPackager));
	RegisterEndpoint(FAPIEndpoint("GET", "getParticle", &UFactoryLibrary::getParticle));
	// RequiresGameThread: reads the live fluid simulation (content, flow) of every pipe
	RegisterEndpoint(FAPIEndpoint("GET", "getPipes", &ULogistics::getPipes).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getPipeJunctions", &ULogistics::getPipeJunctions));
	RegisterEndpoint(FAPIEndpoint("GET", "getPlayer", &UPlayerLibrary::getPlayer).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getPortal", &USupport::getPortal));
	// RequiresGameThread: reads the circuit subsystem's circuit groups, which the game
	// thread rebuilds while players edit the power grid. Served off the uWS event loop
	// this raced and crashed dedicated servers (index 0 into an empty mCircuits).
	RegisterEndpoint(FAPIEndpoint("GET", "getPower", &UPower::getPower).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getPowerSlug", &UResources::getPowerSlug).RequiresGameThread());	
	RegisterEndpoint(FAPIEndpoint("GET", "getPowerUsage", &UPower::getPowerUsage));
	// RequiresGameThread: walks every manufacturer/extractor/generator calling
	// GetProductivity(), which check()s IsInGameThread(). This was the most
	// frequent startup crash - the web UI polls it on a timer.
	RegisterEndpoint(FAPIEndpoint("GET", "getProdStats", &USession::getProdStats).RequiresGameThread());
	// RequiresGameThread: reads the live head lift and flow of every pump
	RegisterEndpoint(FAPIEndpoint("GET", "getPump", &ULogistics::getPump).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getRadarTower", &USupport::getRadarTower));
	RegisterEndpoint(FAPIEndpoint("GET", "getRecipes", &UResearch::getRecipes).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getRefinery", &UFactoryLibrary::getRefinery));
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceGeyser", &UResources::getResourceGeyser).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceDeposit", &UResources::getResourceDeposit).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceNode", &UResources::getResourceNode).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceSink", &USession::getResourceSink));
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceSinkBuilding", &USupport::getResourceSinkBuilding));
	RegisterEndpoint(FAPIEndpoint("GET", "getResourceWell", &UResources::getResourceWell).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getSpawners", &UEnvironment::getSpawners).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getSplitterMerger", &ULogistics::getSplitterMerger));
	RegisterEndpoint(FAPIEndpoint("GET", "getSporeFlowers", &UEnvironment::getSporeFlowers).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getSessionInfo", &USession::getSessionInfo).RequiresGameThread().UseFirstObject());
	RegisterEndpoint(FAPIEndpoint("GET", "getSchematics", &UResearch::getSchematics).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getSinkList", &USession::getSinkList).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getSmelter", &UFactoryLibrary::getSmelter));
	RegisterEndpoint(FAPIEndpoint("GET", "getSpaceElevator", &USupport::getSpaceElevator).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getStorageInv", &UInventory::getStorageInv));
	RegisterEndpoint(FAPIEndpoint("GET", "getSwitches", &UPower::getSwitches));
	RegisterEndpoint(FAPIEndpoint("GET", "getThroughputCounter", &ULogistics::getThroughputCounter));
	RegisterEndpoint(FAPIEndpoint("GET", "getSPWN", &USupport::getSPWN));
	RegisterEndpoint(FAPIEndpoint("GET", "getTractor", &UVehicles::getTractor).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTradingPost", &USupport::getTradingPost).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTrains", &UTrains::getTrains).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTrainRails", &UTrains::getTrainRails).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTrainStation", &UTrains::getTrainStation).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTruck", &UVehicles::getTruck).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTruckStation", &UVehicles::getTruckStation));
	RegisterEndpoint(FAPIEndpoint("GET", "getWorldInv", &UInventory::getWorldInv));
	RegisterEndpoint(FAPIEndpoint("GET", "getResearchTrees", &UResearch::getResearchTrees).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getChatMessages", &UCommunication::getChatMessages).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getItemPickups", &UResources::getItemPickups).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getUnlockItems", &UResources::getUnlockItems).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getTapes", &UResources::getTapes));
	RegisterEndpoint(FAPIEndpoint("GET", "getUObjectCount", &USession::getUObjectCount).UseFirstObject());
	RegisterEndpoint(FAPIEndpoint("GET", "getBlueprints", &USession::getBlueprints));
	RegisterEndpoint(FAPIEndpoint("GET", "getTrainSignals", &UTrains::getTrainSignals).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getVehiclePaths", &UVehicles::getVehiclePaths));
	RegisterEndpoint(FAPIEndpoint("GET", "getCreatures", &UPlayerLibrary::getCreatures));

	// event endpoints
	RegisterEndpoint(FAPIEndpoint("GET", "getFallingGiftBundles", &UEventsLibrary::getFallingGiftBundles).RequiresGameThread());

	//FRM API Endpoint Groups
	RegisterEndpoint(FAPIEndpoint("GET", "getFactory", &UFactoryLibrary::getFactory));
	RegisterEndpoint(FAPIEndpoint("GET", "getGenerators", &UPower::getGenerators).RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("GET", "getVehicles", &UVehicles::getVehicles).RequiresGameThread());

	// post/write endpoints
	RegisterEndpoint(FAPIEndpoint("POST", "setSwitches", &UPower::setSwitches).RequiresAuthentication().RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("POST", "setEnabled", &UCommunication::setEnabled).RequiresAuthentication().RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("POST", "sendChatMessage", &UCommunication::sendChatMessage).RequiresAuthentication().RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("POST", "createPing", &UCommunication::createPing).RequiresAuthentication().RequiresGameThread());
	RegisterEndpoint(FAPIEndpoint("POST", "setModSetting", &UCommunication::setModSetting).RequiresAuthentication().RequiresGameThread());
	

	// API Endpoints Retired - Remove in next update after 1.4.0
	RegisterEndpoint(FAPIEndpoint("GET", "getAll", &AFicsitRemoteMonitoring::getAll));
	
}

void AFicsitRemoteMonitoring::InitOutageNotification() {
	#if (!WITH_EDITOR)
	{
		auto World = GetWorld();
		SUBSCRIBE_UOBJECT_METHOD_AFTER(UFGPowerCircuitGroup, OnFuseSet, [World](UFGPowerCircuitGroup* PowerGroup)
			{
				AFicsitRemoteMonitoring* FicsitRemoteMonitoring = AFicsitRemoteMonitoring::Get(World);
				TArray<FString> FlavorArray = FicsitRemoteMonitoring->Flavor_Power;


				if (UFGPowerCircuit* PowerCircuit = GetValid(PowerGroup->mCircuits[0])) {
					const int32 CircuitID = PowerCircuit->GetCircuitGroupID();
				}
			});
	}
	#endif
}

void AFicsitRemoteMonitoring::InitTrainDerailNotification() {
if (!WITH_EDITOR) {/*

	auto World = GetWorld();
	
	//	void OnCollided( AFGRailroadVehicle* ourVehicle, float ourVelocity, AFGRailroadVehicle* otherVehicle, float otherVelocity, bool shouldDerail );
	SUBSCRIBE_METHOD_AFTER(AFGRailroadSubsystem::OnTrainsCollided, [this](AFGTrain* PriTrain, AFGTrain* SecTrain)
		{
			auto TrainOne = FString::(PriTrain->GetTrainName());
		});*/
	}
}


void AFicsitRemoteMonitoring::RegisterEndpoint(const FAPIEndpoint& Endpoint)
{
	APIEndpoints.Add(Endpoint);

	UE_LOGFMT(LogHttpServer, Log, "Registered API Endpoint: {APIName} - Current number of endpoints registered: {1}", Endpoint.APIName, APIEndpoints.Num());
	
}

FCallEndpointResponse AFicsitRemoteMonitoring::CallEndpoint(UObject* WorldContext, FString InEndpoint, FRequestData RequestData, bool& bSuccess, int32& ErrorCode)
{
    FCallEndpointResponse Response;
    Response.bUseFirstObject = false;
    bSuccess = false;
    TArray<TSharedPtr<FJsonValue>> JsonArray;
	
	TArray<FString> AvailableMethods;
    bool bEndpointFound = false;

	if (!IsValid(WorldContext) || !IsValid(WorldContext->GetWorld()) || WorldContext->GetWorld()->bIsTearingDown)
	{
		UE_LOG(LogHttpServer, Warning, TEXT("Blocked API call: World not ready."));
		ErrorCode = 503;
		AddErrorJson(JsonArray, TEXT("Blocked API call: World not ready."));
		Response.JsonValues = JsonArray;
		return Response;
	}

    for (FAPIEndpoint& EndpointInfo : APIEndpoints)
    {
	    if (EndpointInfo.APIName != InEndpoint) continue;

        if (RequestData.Method != EndpointInfo.Method)
        {
	        AvailableMethods.Add(EndpointInfo.Method);
        	continue;
        }

	    if (EndpointInfo.bRequiresAuthentication && !RequestData.bIsAuthorized)
    	{
    		ErrorCode = 401;
    		AddErrorJson(JsonArray, TEXT("Unauthorized"));
    		Response.JsonValues = JsonArray;
    		return Response;
    	}

        bEndpointFound = true;
        Response.bUseFirstObject = EndpointInfo.bUseFirstObject;

        try {
            if ((EndpointInfo.bRequireGameThread || IsGarbageCollecting()) && !IsInGameThread()) {
                const TSharedRef<FFRMGameThreadCall, ESPMode::ThreadSafe> Call = MakeShared<FFRMGameThreadCall, ESPMode::ThreadSafe>();
                Call->ErrorCode = ErrorCode;
                // The task can run long after it was queued (e.g. the game thread is busy loading a new
                // session), by which time the world may have been torn down and WorldContext freed.
                // Hold it weakly and re-check on the game thread instead of dereferencing a stale pointer.
                // Copy what the task needs: this actor (and its APIEndpoints) belongs to that world too.
                TWeakObjectPtr<UObject> WeakWorldContext = WorldContext;
                const auto FunctionPtr = EndpointInfo.FunctionPtr;
                AsyncTask(ENamedThreads::GameThread, [FunctionPtr, WeakWorldContext, RequestData, Call]() {
					// The web server stopped while this was queued: nobody is waiting for the answer
					if (Call->bAbandoned) return;

					UObject* LiveWorldContext = WeakWorldContext.Get();
					UWorld* World = IsValid(LiveWorldContext) ? LiveWorldContext->GetWorld() : nullptr;
					if (!IsValid(World) || World->bIsTearingDown)
					{
						UE_LOG(LogHttpServer, Warning, TEXT("Blocked API call: World went away before the request ran."));
						Call->ErrorCode = 503;
						TSharedPtr<FJsonObject> JError = MakeShared<FJsonObject>();
						JError->SetStringField(TEXT("error"), TEXT("Blocked API call: World not ready."));
						Call->JsonValues.Add(MakeShared<FJsonValueObject>(JError));
						Call->bComplete = true;
						return;
					}
					if (FunctionPtr)
					{
						(FunctionPtr)(LiveWorldContext, RequestData, Call->JsonValues);  // Use direct function call
						Call->ErrorCode = 200;
						Call->bSuccess = true;
					}
					Call->bComplete = true;
				});

                // Calls from the web server give up once it is stopping: the game thread may be in
                // StopWebSocketServer(), waiting for this very thread. Other callers keep waiting,
                // since they also work while the web server is stopped.
                const bool bFromWebServer = RequestData.Interface == EInterfaceType::Web || RequestData.Interface == EInterfaceType::Socket;
                while (!Call->bComplete) {
                    if (bFromWebServer && GFRMShuttingDown.load(std::memory_order_acquire)) {
                        Call->bAbandoned = true;
                        ErrorCode = 503;
                        AddErrorJson(JsonArray, TEXT("Server is shutting down"));
                        Response.JsonValues = JsonArray;
                        return Response;
                    }
                    FPlatformProcess::Sleep(0.0001f);
                }

                JsonArray = MoveTemp(Call->JsonValues);
                ErrorCode = Call->ErrorCode;
                bSuccess = Call->bSuccess;
            }
			else if (EndpointInfo.FunctionPtr)
			{
				(EndpointInfo.FunctionPtr)(WorldContext, RequestData, JsonArray);  // Use direct function call
				ErrorCode = 200;
				bSuccess = true;
			}
        } catch (const std::exception& e) {
            FString err = FString(e.what());
            UE_LOG(LogHttpServer, Error, TEXT("Exception in CallEndpoint for endpoint '%s': %s"), *InEndpoint, *err);
            AddErrorJson(JsonArray, TEXT("Exception: ") + err);
        } catch (...) {
            UE_LOG(LogHttpServer, Error, TEXT("Unknown exception in CallEndpoint for endpoint '%s'."), *InEndpoint);
            AddErrorJson(JsonArray, TEXT("Unknown exception occurred."));
        }

        break;
    }

	if (AvailableMethods.Num()) {
		ErrorCode = 405;
		AddErrorJson(JsonArray, FString::Printf(
			TEXT("The %s method is not supported for this route. Supported methods: %s."),
			*RequestData.Method,
			*FString::Join(AvailableMethods, TEXT(", "))
		));
	}
    else if (!bEndpointFound) {
        UE_LOG(LogHttpServer, Warning, TEXT("No matching endpoint found for '%s'."), *InEndpoint);
    	ErrorCode = 404;
        AddErrorJson(JsonArray, TEXT("No matching endpoint found."));
    }

    Response.JsonValues = JsonArray;
    return Response;
}

// Helper function to add error messages to JsonArray
void AFicsitRemoteMonitoring::AddErrorJson(TArray<TSharedPtr<FJsonValue>>& JsonArray, const FString& ErrorMessage)
{
    TSharedPtr<FJsonObject> JsonObject = MakeShared<FJsonObject>();
    JsonObject->SetStringField("error", ErrorMessage);
    JsonArray.Add(MakeShared<FJsonValueObject>(JsonObject));
}

void AFicsitRemoteMonitoring::HandleEndpoint(FString InEndpoint, FRequestData RequestData, bool& bSuccess, int32& ErrorCode, FString& Out_Data, EInterfaceType Interface)
{
	bSuccess = false;

	UObject* WorldContext = this->GetWorld();

	RequestData.Interface = Interface;

	auto [JsonValues, bUseFirstObject] = this->CallEndpoint(WorldContext, InEndpoint, RequestData, bSuccess, ErrorCode);

	const bool JSONDebugMode = UFRMConfigManager::GetConfigOrDefault<bool>(TEXT("Debug.JSONDebug"), false);
	
	if (bSuccess && !bUseFirstObject)
	{
		if (Interface == EInterfaceType::Socket)
		{
			const TSharedPtr<FJsonObject> JsonObject = MakeShared<FJsonObject>();
			JsonObject->Values.Add("endpoint", MakeShared<FJsonValueString>(InEndpoint));
			JsonObject->Values.Add("data", MakeShared<FJsonValueArray>(JsonValues));
			Out_Data = UFRM_RequestLibrary::JsonObjectToString(JsonObject, JSONDebugMode);
		}
		else
		{
			Out_Data = UFRM_RequestLibrary::JsonArrayToString(JsonValues, JSONDebugMode);
		}
	} else if (JsonValues.Num() == 0) {
		Out_Data = "{}";
	}
	else
	{
		// return empty object, if JsonValues is empty
		TSharedPtr<FJsonObject> FirstJsonObject = JsonValues[0]->AsObject();
		Out_Data = UFRM_RequestLibrary::JsonObjectToString(FirstJsonObject, JSONDebugMode);
	}
}