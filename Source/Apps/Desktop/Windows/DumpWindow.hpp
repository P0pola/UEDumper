#pragma once

#include <RmlUi/Core/DataModelHandle.h>

namespace DumpWindow
{
	void Bind(Rml::DataModelConstructor& constructor);

	void Update();

	void Start(bool ignoreProblem = false);

	bool Continue(bool ignoreProblem);

	bool Cancel();
}
