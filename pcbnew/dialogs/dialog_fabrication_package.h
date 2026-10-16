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

#ifndef DIALOG_FABRICATION_PACKAGE_H
#define DIALOG_FABRICATION_PACKAGE_H

#include <dialog_shim.h>
#include <exporters/fabrication_package_exporter.h>


class wxCheckBox;
class wxRadioBox;


class DIALOG_FABRICATION_PACKAGE : public DIALOG_SHIM
{
public:
    DIALOG_FABRICATION_PACKAGE( wxWindow* aParent, const wxString& aDefaultOutputDirectory );

    /**
     * Return the output choices currently selected in the dialog.
     */
    FABRICATION_PACKAGE_OPTIONS GetOptions() const;

    /**
     * Validate that at least one output and a destination directory are configured.
     */
    bool TransferDataFromWindow() override;

private:
    /**
     * Enable Gerber format controls only when the Gerber archive is selected.
     */
    void onGerberSelectionChanged( wxCommandEvent& aEvent );

private:
    wxString         m_outputDirectory;
    wxCheckBox*      m_generateGerbers;
    wxRadioBox*      m_drillFormat;
    wxCheckBox*      m_generatePosition;
    wxCheckBox*      m_generateAssemblyPdfs;
    wxCheckBox*      m_generateBom;
};

#endif
