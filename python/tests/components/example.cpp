// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin
//
// A component library around one component of the serial coupling example.

#define main serialCouplingMain
#include "../../../examples/serial_coupling/main.cpp"
#undef main

#include "hydrocouplesdk/component/abstractmodelcomponentinfo.h"
#include "hydrocouplesdk/componentabi.h"

namespace {

class Info : public AbstractModelComponentInfo
{
public:
    Info() : AbstractModelComponentInfo(INFO_ID) {}

    std::unique_ptr<IModelComponent> createComponentInstance() override
    {
        return std::make_unique<COMPONENT>("library.instance");
    }
};

} // namespace

HYDROCOUPLE_DECLARE_COMPONENT(Info)
