/*
 * This program source code file is part of KiCad, a free EDA CAD application.
 *
 * Copyright The KiCad Developers, see AUTHORS.txt for contributors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 */

#ifndef FABRICATION_PACKAGE_EXPORTER_H
#define FABRICATION_PACKAGE_EXPORTER_H

#include <vector>

#include <wx/string.h>


class PCB_EDIT_FRAME;


enum class FABRICATION_DRILL_FORMAT
{
    GERBER_X2,
    EXCELLON
};


struct FABRICATION_PACKAGE_OPTIONS
{
    wxString                   outputDirectory;
    bool                       generateGerbers = true;
    bool                       generatePosition = true;
    bool                       generateAssemblyPdfs = true;
    bool                       generateBom = true;
    FABRICATION_DRILL_FORMAT   drillFormat = FABRICATION_DRILL_FORMAT::GERBER_X2;
};


class FABRICATION_PACKAGE_EXPORTER
{
public:
    explicit FABRICATION_PACKAGE_EXPORTER( PCB_EDIT_FRAME* aFrame );

    /**
     * Generate the selected fabrication outputs from the board currently open in PCB Editor.
     * Returns false and fills aError if an output could not be generated.
     */
    bool Export( const FABRICATION_PACKAGE_OPTIONS& aOptions, std::vector<wxString>& aGeneratedFiles, wxString& aError );

private:
    PCB_EDIT_FRAME* m_frame;
};

#endif
