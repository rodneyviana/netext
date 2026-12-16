#include "specialcases.h"
#include "Indexer.h"
#include "CLRHelper.h"

namespace
{
	// Auxiliary vector entry types (linux/auxvec.h)
	const UINT64 AuxNull = 0;
	const UINT64 AuxUid = 11;
	const UINT64 AuxEuid = 12;
	const UINT64 AuxGid = 13;
	const UINT64 AuxEgid = 14;
	const UINT64 AuxPlatform = 15;
	const UINT64 AuxExecFn = 31;

	// Sanity limits for walking the initial process stack of an ELF core
	const UINT64 MaxArgs = 4096;
	const UINT64 MaxEnv = 16384;
	const UINT64 MaxAuxv = 128;
	const size_t MaxCString = 32 * 1024;

	bool ReadTargetPtr(UINT64 Address, UINT64& Value)
	{
		Value = 0;
		if(FAILED(g_ExtInstancePtr->m_Data->ReadPointersVirtual(1, Address, &Value)))
			return false;
		// ReadPointersVirtual sign-extends 32-bit pointers
		if(g_ExtInstancePtr->m_PtrSize == 4)
			Value &= 0xFFFFFFFF;
		return true;
	}

	// Reads a NUL-terminated (UTF-8) string, one page-bounded chunk at a time so a string ending
	// near the top of the stack mapping does not fail the whole read
	std::string ReadCString(UINT64 Address)
	{
		std::string result;
		if(Address == 0)
			return result;
		char chunk[256];
		while(result.size() < MaxCString)
		{
			UINT64 addr = Address + result.size();
			ULONG toRead = (ULONG)min((UINT64)sizeof(chunk), 0x1000 - (addr & 0xFFF));
			ULONG read = 0;
			if(FAILED(g_ExtInstancePtr->m_Data->ReadVirtual(addr, chunk, toRead, &read)) || read == 0)
				break;
			size_t len = strnlen(chunk, read);
			result.append(chunk, len);
			if(len < read)
				break;
		}
		return result;
	}

	std::vector<std::string> ModuleNames()
	{
		std::vector<std::string> names;
		ULONG loaded = 0, unloaded = 0;
		if(FAILED(g_ExtInstancePtr->m_Symbols->GetNumberModules(&loaded, &unloaded)))
			return names;
		for(ULONG i = 0; i < loaded; i++)
		{
			char name[MAX_PATH] = {0};
			if(SUCCEEDED(g_ExtInstancePtr->m_Symbols->GetModuleNames(i, 0, NULL, 0, NULL, name, sizeof(name), NULL, NULL, 0, NULL)))
				names.push_back(name);
		}
		return names;
	}

	std::vector<std::string> ModuleImagePaths()
	{
		std::vector<std::string> paths;
		ULONG loaded = 0, unloaded = 0;
		if(FAILED(g_ExtInstancePtr->m_Symbols->GetNumberModules(&loaded, &unloaded)))
			return paths;
		for(ULONG i = 0; i < loaded; i++)
		{
			char name[1024] = {0};
			if(SUCCEEDED(g_ExtInstancePtr->m_Symbols2->GetModuleNameString(DEBUG_MODNAME_IMAGE, i, 0, name, sizeof(name), NULL)))
				paths.push_back(name);
		}
		return paths;
	}

	// Resolves the first of Symbols found in a module whose dbgeng name starts with one of
	// Prefixes. dbgeng strips one leading underscore from ELF symbols (__libc_stack_end is
	// listed as _libc_stack_end), so callers pass both spellings
	UINT64 FindSymbolInModules(const std::vector<std::string>& Prefixes, const std::vector<std::string>& Symbols)
	{
		for(auto& modName : ModuleNames())
		{
			bool match = false;
			for(auto& p : Prefixes)
			{
				if(modName.compare(0, p.size(), p) == 0)
				{
					match = true;
					break;
				}
			}
			if(!match)
				continue;
			for(auto& s : Symbols)
			{
				UINT64 offset = 0;
				std::string full = modName + "!" + s;
				// S_FALSE means more than one match (environ is listed twice): still usable
				if(SUCCEEDED(g_ExtInstancePtr->m_Symbols->GetOffsetByName(full.c_str(), &offset)) && offset != 0)
					return offset;
			}
		}
		return 0;
	}

	// Version folder of a shared framework (e.g. Microsoft.NETCore.App/10.0.10/) taken from the
	// path of any module loaded from it. Empty for self-contained apps
	bool FindSharedFramework(const std::string& Framework, std::string& Version, std::string& Folder)
	{
		std::regex exp(std::string("^(.*[/\\\\]") + Framework + "[/\\\\]([^/\\\\]+))[/\\\\]", std::regex::icase);
		for(auto& path : ModuleImagePaths())
		{
			std::smatch m;
			if(std::regex_search(path, m, exp))
			{
				Folder = m[1].str();
				Version = m[2].str();
				return true;
			}
		}
		return false;
	}

	std::string BaseName(const std::string& Path)
	{
		size_t pos = Path.find_last_of("/\\");
		return pos == std::string::npos ? Path : Path.substr(pos + 1);
	}

	std::string QuoteArg(const std::string& Arg)
	{
		if(Arg.size() > 0 && Arg.find_first_of(" \t\"'") == std::string::npos)
			return Arg;
		std::string quoted("\"");
		for(char c : Arg)
		{
			if(c == '"' || c == '\\')
				quoted += '\\';
			quoted += c;
		}
		return quoted + "\"";
	}

	CLRDATA_ADDRESS FirstOfType(const wchar_t* TypeName)
	{
		MatchingAddresses addresses;
		indc->GetByType(TypeName, addresses);
		AddressEnum adenum;
		adenum.Start(addresses);
		return adenum.GetNext();
	}

	void AllOfType(const wchar_t* TypeName, std::vector<CLRDATA_ADDRESS>& Result)
	{
		MatchingAddresses addresses;
		indc->GetByType(TypeName, addresses);
		AddressEnum adenum;
		adenum.Start(addresses);
		while(CLRDATA_ADDRESS curr = adenum.GetNext())
			Result.push_back(curr);
	}

	std::wstring FieldString(varMap& Fields, const char* Name)
	{
		varMap::iterator f = Fields.find(Name);
		if(f == Fields.end() || !f->second.IsValid || f->second.Value.ptr == 0)
			return L"";
		return f->second.strValue;
	}

	CLRDATA_ADDRESS FieldPtr(varMap& Fields, const char* Name)
	{
		varMap::iterator f = Fields.find(Name);
		if(f == Fields.end() || !f->second.IsValid)
			return 0;
		return f->second.Value.ptr;
	}

	int FieldInt(varMap& Fields, const char* Name, int Default = -1)
	{
		varMap::iterator f = Fields.find(Name);
		if(f == Fields.end() || !f->second.IsValid)
			return Default;
		return f->second.Value.i32;
	}

	bool FieldBool(varMap& Fields, const char* Name)
	{
		varMap::iterator f = Fields.find(Name);
		if(f == Fields.end() || !f->second.IsValid)
			return false;
		return f->second.Value.b;
	}

	// Elements [0, Size) of a List<T>'s _items array, skipping nulls
	std::vector<CLRDATA_ADDRESS> ListItems(CLRDATA_ADDRESS Items, int Size)
	{
		std::vector<CLRDATA_ADDRESS> all, result;
		if(Items == 0 || Size <= 0)
			return result;
		SpecialCases::EnumArray(Items, 0, NULL, &all);
		for(int i = 0; i < Size && i < (int)all.size(); i++)
		{
			if(all[i] != 0)
				result.push_back(all[i]);
		}
		return result;
	}
}

bool EXT_CLASS::HasWindowsPeb()
{
	DEBUG_VALUE v;
	ZeroMemory(&v, sizeof(v));
	ULONG remainder = 0;
	if(FAILED(g_ExtInstancePtr->m_Control->Evaluate("@$peb", DEBUG_VALUE_INT64, &v, &remainder)))
		return false;
	return v.I64 != 0;
}

std::wstring EXT_CLASS::Utf8ToWide(const std::string& Str)
{
	if(Str.size() == 0)
		return L"";
	int len = ::MultiByteToWideChar(CP_UTF8, 0, Str.c_str(), (int)Str.size(), NULL, 0);
	if(len <= 0)
		return std::wstring(Str.begin(), Str.end());
	std::wstring result(len, L'\0');
	::MultiByteToWideChar(CP_UTF8, 0, Str.c_str(), (int)Str.size(), &result[0], len);
	return result;
}

// An ELF core has no PEB. glibc keeps what the PEB would hold on the initial process stack:
//   [__libc_stack_end] -> argc, argv[0..argc-1], NULL, envp[...], NULL, auxv (type,value)..., AT_NULL
// ld.so exports __libc_stack_end and libc exports environ (the current environment, which
// setenv may have moved off the stack). When __libc_stack_end cannot be resolved (e.g. musl),
// argv is recovered by walking back from environ while it still points at the initial stack
bool EXT_CLASS::GetLinuxProcessInfo(LinuxProcInfo& Info)
{
	Info = LinuxProcInfo();
	UINT64 ptrSize = g_ExtInstancePtr->m_PtrSize;
	UINT64 argvStart = 0;
	UINT64 argc = 0;

	UINT64 stackEndVar = FindSymbolInModules({ "ld_" }, { "_libc_stack_end", "__libc_stack_end" });
	UINT64 stackEnd = 0;
	if(stackEndVar && ReadTargetPtr(stackEndVar, stackEnd) && stackEnd)
	{
		UINT64 count = 0;
		UINT64 terminator = 1;
		if(ReadTargetPtr(stackEnd, count) && count < MaxArgs
			&& ReadTargetPtr(stackEnd + (count + 1) * ptrSize, terminator) && terminator == 0)
		{
			argc = count;
			argvStart = stackEnd + ptrSize;
		}
	}

	UINT64 environVar = FindSymbolInModules({ "libc_so", "ld_" }, { "environ", "_environ", "__environ" });
	UINT64 environPtr = 0;
	if(environVar)
		ReadTargetPtr(environVar, environPtr);

	if(argvStart == 0 && environPtr != 0)
	{
		// envp[-1] is argv's NULL terminator; argc is the first word, walking back, whose value
		// equals the number of argv pointers passed so far
		UINT64 argvEnd = environPtr - ptrSize;
		UINT64 terminator = 1;
		if(ReadTargetPtr(argvEnd, terminator) && terminator == 0)
		{
			for(UINT64 j = 1; j <= MaxArgs + 1; j++)
			{
				UINT64 word = 0;
				if(!ReadTargetPtr(argvEnd - j * ptrSize, word))
					break;
				if(word == j - 1)
				{
					argc = j - 1;
					argvStart = argvEnd - argc * ptrSize;
					break;
				}
				if(word == 0)
					break;
			}
		}
	}

	if(argvStart != 0)
	{
		Info.hasArgs = true;
		for(UINT64 i = 0; i < argc; i++)
		{
			UINT64 str = 0;
			if(!ReadTargetPtr(argvStart + i * ptrSize, str))
				break;
			Info.argv.push_back(ReadCString(str));
		}

		// Original envp follows argv's NULL; the auxiliary vector follows envp's NULL
		UINT64 envp = argvStart + (argc + 1) * ptrSize;
		UINT64 entry = 1;
		UINT64 i = 0;
		while(i < MaxEnv && ReadTargetPtr(envp + i * ptrSize, entry) && entry != 0)
			i++;
		if(entry == 0)
		{
			if(environPtr == 0)
				environPtr = envp;
			UINT64 auxv = envp + (i + 1) * ptrSize;
			for(UINT64 k = 0; k < MaxAuxv; k++)
			{
				UINT64 type = 0, value = 0;
				if(!ReadTargetPtr(auxv + 2 * k * ptrSize, type) || !ReadTargetPtr(auxv + (2 * k + 1) * ptrSize, value))
					break;
				if(type == AuxNull)
				{
					Info.hasAuxv = Info.auxv.size() > 0;
					break;
				}
				Info.auxv[type] = value;
			}
			if(!Info.hasAuxv)
				Info.auxv.clear();
		}
	}

	if(environPtr != 0)
	{
		for(UINT64 i = 0; i < MaxEnv; i++)
		{
			UINT64 str = 0;
			if(!ReadTargetPtr(environPtr + i * ptrSize, str) || str == 0)
				break;
			Info.environment.push_back(ReadCString(str));
		}
	}

	if(Info.hasAuxv && Info.auxv.find(AuxExecFn) != Info.auxv.end())
		Info.execFn = ReadCString(Info.auxv[AuxExecFn]);

	return Info.hasArgs || Info.hasAuxv || Info.environment.size() > 0;
}

void EXT_CLASS::LinuxProcessInternal()
{
	LinuxProcInfo info;
	bool found = GetLinuxProcessInfo(info);

	std::map<std::wstring, std::wstring> envVars = GetProcessEnvVar();
	// The GetVar macro is a bare ternary; a lambda is safe inside larger expressions
	auto env = [&envVars](const wchar_t* Name) -> std::wstring
	{
		auto it = envVars.find(Name);
		return it == envVars.end() ? std::wstring() : it->second;
	};

	// Parent pid and process name are only in the core's NT_PRPSINFO note. dbgeng does not
	// expose it through an API, so read it from WinDbg's ELF extension when it is available
	std::string ppid, fname;
	try
	{
		std::string ps = Execute("!ELFBinComposition.ntprpsinfo");
		std::smatch m;
		if(std::regex_search(ps, m, std::regex("ppid:\\s*(\\d+)")))
			ppid = m[1].str();
		if(std::regex_search(ps, m, std::regex("fname:\\s*(\\S+)")))
			fname = m[1].str();
	} catch(...)
	{
	}

	std::string exePath = info.execFn;
	if(exePath.size() == 0 && info.argv.size() > 0)
		exePath = info.argv[0];

	Out("Linux Process (no IIS/AppPool on this platform)\n");
	Out("================================\n");
	if(fname.size() == 0)
		fname = BaseName(exePath);
	if(fname.size() > 0)
		Out("Process Name         : %s\n", fname.c_str());
	ULONG pid = 0;
	if(SUCCEEDED(m_System->GetCurrentProcessSystemId(&pid)))
	{
		Out("Process ID           : %u", pid);
		if(ppid.size() > 0)
			Out(" (parent: %s)", ppid.c_str());
		Out("\n");
	}
	if(exePath.size() > 0)
		Out("Executable           : %S\n", Utf8ToWide(exePath).c_str());
	if(info.hasArgs)
	{
		std::string cmdLine;
		for(size_t i = 0; i < info.argv.size(); i++)
		{
			if(i > 0)
				cmdLine += " ";
			cmdLine += QuoteArg(info.argv[i]);
		}
		Out("Full Command Line    : %S\n", Utf8ToWide(cmdLine).c_str());
	}

	wstring user = env(L"USER");
	if(user.size() == 0)
		user = env(L"LOGNAME");
	if(info.hasAuxv)
	{
		UINT64 uid = info.auxv[AuxUid], euid = info.auxv[AuxEuid];
		UINT64 gid = info.auxv[AuxGid], egid = info.auxv[AuxEgid];
		Out("Process Account      : ");
		if(user.size() > 0)
			Out("%S ", user.c_str());
		Out("(uid=%I64u gid=%I64u", uid, gid);
		if(euid != uid || egid != gid)
			Out(" euid=%I64u egid=%I64u", euid, egid);
		Out(")\n");
		if(info.auxv.find(AuxPlatform) != info.auxv.end())
		{
			std::string platform = ReadCString(info.auxv[AuxPlatform]);
			if(platform.size() > 0)
				Out("Platform             : %s\n", platform.c_str());
		}
	} else if(user.size() > 0)
	{
		Out("Process Account      : %S\n", user.c_str());
	}

	wstring host = env(L"HOSTNAME");
	Out("Machine Name         : %S\n", host.size() > 0 ? host.c_str() : L"(HOSTNAME not set in the process environment)");

	std::string version, folder;
	if(FindSharedFramework("Microsoft.NETCore.App", version, folder))
		Out(".NET Runtime         : %s (%S)\n", version.c_str(), Utf8ToWide(folder).c_str());
	else
		Out(".NET Runtime         : not loaded from a shared framework (self-contained app?)\n");

	// What started the process: the closest Linux analog to "which AppPool/service owns this"
	std::vector<std::string> hints;
	if(env(L"INVOCATION_ID").size() > 0 || env(L"JOURNAL_STREAM").size() > 0)
		hints.push_back("systemd service");
	if(env(L"KUBERNETES_SERVICE_HOST").size() > 0)
		hints.push_back("Kubernetes pod");
	if(env(L"DOTNET_RUNNING_IN_CONTAINER") == L"true" || env(L"container").size() > 0)
		hints.push_back("container");
	if(hints.size() == 0 && env(L"TERM").size() > 0)
		hints.push_back("interactive shell (TERM is set)");
	if(hints.size() > 0)
	{
		std::string launched;
		for(size_t i = 0; i < hints.size(); i++)
		{
			if(i > 0)
				launched += ", ";
			launched += hints[i];
		}
		Out("Launched By          : %s\n", launched.c_str());
	}

	const wchar_t* hostingVars[] = { L"ASPNETCORE_ENVIRONMENT", L"DOTNET_ENVIRONMENT", L"ASPNETCORE_URLS",
		L"ASPNETCORE_HTTP_PORTS", L"ASPNETCORE_HTTPS_PORTS", L"DOTNET_URLS", L"ASPNETCORE_CONTENTROOT",
		L"DOTNET_gcServer", L"DOTNET_GCHeapHardLimit", L"DOTNET_GCHeapCount", L"DOTNET_GCgen0size" };
	bool header = false;
	for(auto name : hostingVars)
	{
		wstring value = env(name);
		if(value.size() == 0)
			continue;
		if(!header)
		{
			Out("Hosting Variables    :\n");
			header = true;
		}
		Out("   %S=%S\n", name, value.c_str());
	}
	if(envVars.size() > 0)
		Dml("Environment          : %u variable(s), use <link cmd=\"!wvar\">!wvar</link> to list them\n", (ULONG)envVars.size());
	if(!found)
		Out("Note: the initial process stack (argv/envp/auxv) could not be located in this core\n");
}

void EXT_CLASS::AspNetCoreHostInternal()
{
	// Only .NET Core/.NET 5+ hosts ASP.NET Core; stay quiet (no CLR init noise) otherwise,
	// e.g. for a classic w3wp/System.Web process
	NativeModule coreClr("coreclr");
	NativeModule libCoreClr("libcoreclr");
	if(!coreClr.IsValid() && !libCoreClr.IsValid())
		return;
	if(FAILED(INIT_API()))
		return;
	if(!indc)
	{
		Dml("\nTo include the ASP.NET Core host details, run <link cmd=\"!windex;!wapppool\">!windex</link> first\n");
		return;
	}

	// Web host (Microsoft.AspNetCore.Hosting) carries WebRootPath; the generic host one does not
	CLRDATA_ADDRESS hostEnv = FirstOfType(L"Microsoft.AspNetCore.Hosting.HostingEnvironment");
	if(!hostEnv)
		hostEnv = FirstOfType(L"Microsoft.Extensions.Hosting.Internal.HostingEnvironment");
	std::vector<CLRDATA_ADDRESS> serverOptions;
	AllOfType(L"Microsoft.AspNetCore.Server.Kestrel.Core.KestrelServerOptions", serverOptions);
	if(!hostEnv && serverOptions.size() == 0)
		return;

	Out("\nASP.NET Core Host\n");
	Out("================================\n");
	if(hostEnv)
	{
		std::vector<std::string> fields;
		fields.push_back("_ApplicationName_k__BackingField");
		fields.push_back("_EnvironmentName_k__BackingField");
		fields.push_back("_ContentRootPath_k__BackingField");
		fields.push_back("_WebRootPath_k__BackingField");
		varMap fieldV;
		DumpFields(hostEnv, fields, 0, &fieldV);
		Out("Application Name     : %S\n", FieldString(fieldV, "_ApplicationName_k__BackingField").c_str());
		Out("Environment          : %S\n", FieldString(fieldV, "_EnvironmentName_k__BackingField").c_str());
		Out("Content Root         : %S\n", FieldString(fieldV, "_ContentRootPath_k__BackingField").c_str());
		wstring webRoot = FieldString(fieldV, "_WebRootPath_k__BackingField");
		Out("Web Root             : %S\n", webRoot.size() > 0 ? webRoot.c_str() : L"(not set)");
	}
	std::string version, folder;
	if(FindSharedFramework("Microsoft.AspNetCore.App", version, folder))
		Out("ASP.NET Core Version : %s (%S)\n", version.c_str(), Utf8ToWide(folder).c_str());
	if(hostEnv)
		Dml("Hosting Environment  : <link cmd=\"!wdo %p\">%p</link>\n", hostEnv, hostEnv);

	CLRDATA_ADDRESS server = FirstOfType(L"Microsoft.AspNetCore.Server.Kestrel.Core.KestrelServerImpl");
	if(server)
	{
		std::vector<std::string> fields;
		fields.push_back("_hasStarted");
		fields.push_back("_serverAddresses._InternalCollection_k__BackingField._addresses._items");
		fields.push_back("_serverAddresses._InternalCollection_k__BackingField._addresses._size");
		fields.push_back("_serverAddresses._PreferHostingUrls_k__BackingField");
		varMap fieldV;
		DumpFields(server, fields, 0, &fieldV);
		Out("\nKestrel Server\n");
		Out("================================\n");
		Dml("Server Object        : <link cmd=\"!wdo %p\">%p</link>\n", server, server);
		Out("Started              : %s\n", FieldBool(fieldV, "_hasStarted") ? "Yes" : "No");
		std::vector<CLRDATA_ADDRESS> addresses = ListItems(
			FieldPtr(fieldV, "_serverAddresses._InternalCollection_k__BackingField._addresses._items"),
			FieldInt(fieldV, "_serverAddresses._InternalCollection_k__BackingField._addresses._size", 0));
		Out("Server Addresses     : %s\n", addresses.size() == 0 ? "(none)" : "");
		for(auto addr : addresses)
		{
			ObjDetail str(addr);
			if(str.IsValid() && str.IsString())
				Out("   %S\n", str.String().c_str());
		}
		if(FieldBool(fieldV, "_serverAddresses._PreferHostingUrls_k__BackingField"))
			Out("Prefer Hosting URLs  : Yes\n");
	}

	for(auto options : serverOptions)
	{
		std::vector<std::string> fields;
		fields.push_back("_OptionsInUse_k__BackingField._items");
		fields.push_back("_OptionsInUse_k__BackingField._size");
		fields.push_back("_CodeBackedListenOptions_k__BackingField._size");
		fields.push_back("_ConfigurationBackedListenOptions_k__BackingField._size");
		fields.push_back("_AddServerHeader_k__BackingField");
		fields.push_back("_AllowSynchronousIO_k__BackingField");
		fields.push_back("_Limits_k__BackingField");
		fields.push_back("_IsDevelopmentCertificateLoaded_k__BackingField");
		varMap fieldV;
		DumpFields(options, fields, 0, &fieldV);

		Out("\nKestrel Options\n");
		Out("================================\n");
		Dml("Options Object       : <link cmd=\"!wdo %p\">%p</link>\n", options, options);
		Out("Add Server Header    : %s\n", FieldBool(fieldV, "_AddServerHeader_k__BackingField") ? "Yes" : "No");
		Out("Allow Synchronous IO : %s\n", FieldBool(fieldV, "_AllowSynchronousIO_k__BackingField") ? "Yes" : "No");
		Out("Dev Certificate Used : %s\n", FieldBool(fieldV, "_IsDevelopmentCertificateLoaded_k__BackingField") ? "Yes" : "No");
		CLRDATA_ADDRESS limits = FieldPtr(fieldV, "_Limits_k__BackingField");
		if(limits)
			Dml("Limits               : <link cmd=\"!wdo %p\">%p</link>\n", limits, limits);
		Out("Listen Options       : %i in use (%i from code, %i from configuration)\n",
			FieldInt(fieldV, "_OptionsInUse_k__BackingField._size", 0),
			FieldInt(fieldV, "_CodeBackedListenOptions_k__BackingField._size", 0),
			FieldInt(fieldV, "_ConfigurationBackedListenOptions_k__BackingField._size", 0));

		std::vector<CLRDATA_ADDRESS> listen = ListItems(FieldPtr(fieldV, "_OptionsInUse_k__BackingField._items"),
			FieldInt(fieldV, "_OptionsInUse_k__BackingField._size", 0));
		if(listen.size() > 0)
		{
			Out("\nAddress          Endpoint                         TLS Protocols        Config Endpoint\n");
			for(auto lo : listen)
			{
				if(IsInterrupted())
					return;
				std::vector<std::string> loFields;
				loFields.push_back("_EndPoint_k__BackingField");
				loFields.push_back("_IsTls_k__BackingField");
				varMap loV;
				DumpFields(lo, loFields, 0, &loV);
				CLRDATA_ADDRESS ep = FieldPtr(loV, "_EndPoint_k__BackingField");
				std::string epText = SpecialCases::PrettyPrint(ep);
				if(epText.size() == 0 && ep != 0)
				{
					// Unix domain socket / named pipe / file handle endpoints have no pretty printer
					ObjDetail epObj(ep);
					epText = epObj.IsValid() ? (const char*)CW2A(epObj.TypeName().c_str()) : "?";
				}
				Dml("<link cmd=\"!wdo %p\">%p</link> ", lo, lo);
				if(sizeof(void*) == 4)
					Out("        ");
				Out("%-32s %-3s ", epText.c_str(), FieldBool(loV, "_IsTls_k__BackingField") ? "Yes" : "No");
				FromFlags flagsQ;
				ZeroMemory(&flagsQ, sizeof(flagsQ));
				flagsQ.cmd = "$rpad($enumname(_protocols),0n16), \" \", $if(_EndpointConfig_k__BackingField, _EndpointConfig_k__BackingField._Name_k__BackingField, \"-\")";
				flagsQ.fobj = true;
				flagsQ.nofield = true;
				flagsQ.nospace = true;
				flagsQ.obj = lo;
				wfrom_internal(flagsQ);
			}
		}
	}

	// ConfigurationReader: the parsed "Kestrel" configuration section (endpoints, named
	// certificates and endpoint defaults). Field names verified on ASP.NET Core 10
	std::vector<CLRDATA_ADDRESS> readers;
	AllOfType(L"Microsoft.AspNetCore.Server.Kestrel.Core.Internal.ConfigurationReader", readers);
	for(auto reader : readers)
	{
		if(IsInterrupted())
			return;
		std::vector<std::string> fields;
		fields.push_back("_configuration._path");
		fields.push_back("_endpoints._items");
		fields.push_back("_endpoints._size");
		fields.push_back("_certificates");
		fields.push_back("_certificates._count");
		fields.push_back("_endpointDefaults");
		varMap fieldV;
		DumpFields(reader, fields, 0, &fieldV);

		Out("\nKestrel Configuration\n");
		Out("================================\n");
		Dml("Configuration Reader : <link cmd=\"!wdo %p\">%p</link>\n", reader, reader);
		wstring section = FieldString(fieldV, "_configuration._path");
		Out("Configuration Path   : %S\n", section.size() > 0 ? section.c_str() : L"(root)");
		CLRDATA_ADDRESS certs = FieldPtr(fieldV, "_certificates");
		int certCount = FieldInt(fieldV, "_certificates._count", 0);
		if(certs && certCount > 0)
			Dml("Named Certificates   : %i (<link cmd=\"!wdict %p\">list</link>)\n", certCount, certs);
		else
			Out("Named Certificates   : 0\n");
		CLRDATA_ADDRESS defaults = FieldPtr(fieldV, "_endpointDefaults");
		if(defaults)
		{
			Out("Endpoint Defaults    : ");
			FromFlags flagsQ;
			ZeroMemory(&flagsQ, sizeof(flagsQ));
			flagsQ.cmd = "\"Protocols=\", $if(_Protocols_k__BackingField.hasValue, $enumname(_Protocols_k__BackingField.value), \"(default)\"), "
				"\" SslProtocols=\", $if(_SslProtocols_k__BackingField.hasValue, $enumname(_SslProtocols_k__BackingField.value), \"(default)\"), "
				"\" ClientCertificateMode=\", $if(_ClientCertificateMode_k__BackingField.hasValue, $enumname(_ClientCertificateMode_k__BackingField.value), \"(default)\")";
			flagsQ.fobj = true;
			flagsQ.nofield = true;
			flagsQ.nospace = true;
			flagsQ.obj = defaults;
			wfrom_internal(flagsQ);
		}

		std::vector<CLRDATA_ADDRESS> endpoints = ListItems(FieldPtr(fieldV, "_endpoints._items"), FieldInt(fieldV, "_endpoints._size", 0));
		Out("Configured Endpoints : %u\n", (ULONG)endpoints.size());
		for(auto ep : endpoints)
		{
			if(IsInterrupted())
				return;
			// Certificate Password is deliberately never read or displayed
			Dml("   <link cmd=\"!wdo %p\">%p</link> ", ep, ep);
			FromFlags flagsQ;
			ZeroMemory(&flagsQ, sizeof(flagsQ));
			flagsQ.cmd = "_Name_k__BackingField, \" Url=\", $isnull(_Url_k__BackingField, \"\"), "
				"\" Protocols=\", $if(_Protocols_k__BackingField.hasValue, $enumname(_Protocols_k__BackingField.value), \"(default)\"), "
				"$if(_Certificate_k__BackingField, \" Certificate=\" + $isnull(_Certificate_k__BackingField._Path_k__BackingField, \"\") + $isnull(_Certificate_k__BackingField._Subject_k__BackingField, \"\") + \" \" + $isnull(_Certificate_k__BackingField._Store_k__BackingField, \"\") + \" \" + $isnull(_Certificate_k__BackingField._Location_k__BackingField, \"\"), \"\")";
			flagsQ.fobj = true;
			flagsQ.nofield = true;
			flagsQ.nospace = true;
			flagsQ.obj = ep;
			wfrom_internal(flagsQ);
		}
	}
}

EXT_COMMAND(wapppool,
	"Display the Application Pool details",
	"{custom}"
)
{
	if(!HasWindowsPeb())
	{
		// ELF (Linux) core: no PEB, no IIS. Show the process/host equivalents instead
		LinuxProcessInternal();
		AspNetCoreHostInternal();
		return;
	}

	ExtRemoteTyped Peb("(ntdll!_PEB*)@$extin", EvalExprU64("@$peb"));
	ExtRemoteTyped size = Peb.Field("ProcessParameters.CommandLine.Length");
	ExtRemoteTyped Command = Peb.Field("ProcessParameters.CommandLine.Buffer");
	ZeroMemory(NameBuffer, sizeof(NameBuffer));

	USHORT realSize = size.GetUshort();

	if (realSize > (MAX_MTNAME - 1))
		realSize = MAX_MTNAME - 1;

	ULONG64 Addr = Command.GetPtr();
	ExtRemoteData buffer(Addr, realSize);
	buffer.ReadBuffer(NameBuffer, realSize, false);


	std::wstring cmdLine((wchar_t*)NameBuffer);

	std::wregex exp(L"(w3wp.exe)\\s+-ap\\s+\"([^\"]+)\"\\s+-v\\s+\"([^\"]+)\"");

	std::wsmatch matches;

	if (!std::regex_search(cmdLine, matches, exp))
	{
		Out("It is not a w3wp process or Application Pool is not defined\n");
		// Self-hosted process (e.g. ASP.NET Core on Kestrel): show the process-level equivalents
		auto envVars = EXT_CLASS::GetProcessEnvVar();
		Out("\nProcess (not hosted by IIS)\n");
		Out("================================\n");
		ULONG pid = 0;
		if(SUCCEEDED(m_System->GetCurrentProcessSystemId(&pid)))
			Out("Process ID           : %u\n", pid);
		Out("Full Command Line    : %S\n", cmdLine.c_str());
		Out("Process Account      : %S\n", EXT_CLASS::GetProcessAccount().c_str());
		Out("Machine Name         : %S\n", GetVar(L"COMPUTERNAME").c_str());
		std::string version, folder;
		if(FindSharedFramework("Microsoft.NETCore.App", version, folder))
			Out(".NET Runtime         : %s (%s)\n", version.c_str(), folder.c_str());
		AspNetCoreHostInternal();
		return;
	}

	Out("AppPool Name         : %S\n", matches[2].str().c_str());
	Out("AppPool .NET Version : %S\n", matches[3].str().c_str());
	NativeModule mod("w3wp");
	if(mod.IsValid())
	{
		ModuleVersion version = mod.GetVersionInfo();
		Out("IIS Version          : %i.%i.%i.%i\n", version.Major, version.Minor, version.Build, version.Revision);
	}
	auto envVars = EXT_CLASS::GetProcessEnvVar();
	Out("Full Command Line    : %S\n", NameBuffer);
	Out("Process Account      : %S\n", EXT_CLASS::GetProcessAccount().c_str());
	Out("Machine Name         : %S\n", GetVar(L"COMPUTERNAME").c_str());

	wstring domainName = GetVar(L"USERDOMAIN");

	if(domainName.size() != 0)
	{
		Out("Domain Name          : %S\n", domainName.c_str());
	}

	// ASP.NET Core in-process (ANCM) inside w3wp
	AspNetCoreHostInternal();
}
