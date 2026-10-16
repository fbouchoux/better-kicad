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

#include <dialogs/dialog_fabrication_package.h>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/msgdlg.h>
#include <wx/radiobox.h>
#include <wx/sizer.h>
#include <wx/statbox.h>
#include <wx/stattext.h>


/**
 * Construct the fabrication package selection dialog.
 */
DIALOG_FABRICATION_PACKAGE::DIALOG_FABRICATION_PACKAGE( wxWindow* aParent, const wxString& aDefaultOutputDirectory ) :
        DIALOG_SHIM( aParent, wxID_ANY, _( "Export Fabrication Files" ) ),
        m_outputDirectory( aDefaultOutputDirectory )
{
    // Describe the combined export and keep all output choices together
    wxBoxSizer* mainSizer = new wxBoxSizer( wxVERTICAL );
    mainSizer->Add( new wxStaticText( this, wxID_ANY, _( "Select the files to generate from the current board:" ) ), 0, wxALL | wxEXPAND, 12 );

    wxStaticBoxSizer* outputSizer = new wxStaticBoxSizer( wxVERTICAL, this, _( "Fabrication outputs" ) );
    m_generateGerbers = new wxCheckBox( outputSizer->GetStaticBox(), wxID_ANY, _( "Gerber and drill files (.zip)" ) );
    m_generateGerbers->SetValue( true );
    outputSizer->Add( m_generateGerbers, 0, wxTOP | wxRIGHT | wxLEFT, 8 );

    const wxString formats[] = {
        _( "Gerber X2 with Gerber X2 drill files" ),
        _( "RS-274X with Excellon drill files" )
    };
    m_drillFormat = new wxRadioBox( outputSizer->GetStaticBox(), wxID_ANY, _( "Gerber format" ), wxDefaultPosition, wxDefaultSize, 2, formats, 1, wxRA_SPECIFY_ROWS );
    m_drillFormat->SetSelection( 0 );
    outputSizer->Add( m_drillFormat, 0, wxALL | wxEXPAND, 8 );

    m_generatePosition = new wxCheckBox( outputSizer->GetStaticBox(), wxID_ANY, _( "Pick-and-place file (.csv)" ) );
    m_generatePosition->SetValue( true );
    outputSizer->Add( m_generatePosition, 0, wxBOTTOM | wxRIGHT | wxLEFT, 8 );

    m_generateAssemblyPdfs = new wxCheckBox( outputSizer->GetStaticBox(), wxID_ANY, _( "Top and bottom assembly drawings (.pdf)" ) );
    m_generateAssemblyPdfs->SetValue( true );
    outputSizer->Add( m_generateAssemblyPdfs, 0, wxBOTTOM | wxRIGHT | wxLEFT, 8 );

    m_generateBom = new wxCheckBox( outputSizer->GetStaticBox(), wxID_ANY, _( "Formatted bill of materials (.xlsx)" ) );
    m_generateBom->SetValue( true );
    outputSizer->Add( m_generateBom, 0, wxBOTTOM | wxRIGHT | wxLEFT, 8 );
    mainSizer->Add( outputSizer, 0, wxRIGHT | wxLEFT | wxBOTTOM | wxEXPAND, 12 );

    // Show the fixed production destination shared by every selected output
    wxStaticBoxSizer* destinationSizer = new wxStaticBoxSizer( wxVERTICAL, this, _( "Output directory" ) );
    destinationSizer->Add( new wxStaticText( destinationSizer->GetStaticBox(), wxID_ANY, m_outputDirectory ), 0, wxALL | wxEXPAND, 8 );
    mainSizer->Add( destinationSizer, 0, wxRIGHT | wxLEFT | wxBOTTOM | wxEXPAND, 12 );

    // Add standard generate and cancel buttons
    wxStdDialogButtonSizer* buttons = new wxStdDialogButtonSizer();
    buttons->AddButton( new wxButton( this, wxID_OK ) );
    buttons->AddButton( new wxButton( this, wxID_CANCEL ) );
    buttons->Realize();
    mainSizer->Add( buttons, 0, wxALL | wxEXPAND, 12 );

    SetSizerAndFit( mainSizer );
    SetupStandardButtons( { { wxID_OK, _( "Generate" ) }, { wxID_CANCEL, _( "Cancel" ) } } );
    m_generateGerbers->Bind( wxEVT_CHECKBOX, &DIALOG_FABRICATION_PACKAGE::onGerberSelectionChanged, this );
    finishDialogSettings();
}


/**
 * Return the selected fabrication package options.
 */
FABRICATION_PACKAGE_OPTIONS DIALOG_FABRICATION_PACKAGE::GetOptions() const
{
    FABRICATION_PACKAGE_OPTIONS options;
    options.outputDirectory = m_outputDirectory;
    options.generateGerbers = m_generateGerbers->GetValue();
    options.generatePosition = m_generatePosition->GetValue();
    options.generateAssemblyPdfs = m_generateAssemblyPdfs->GetValue();
    options.generateBom = m_generateBom->GetValue();
    options.drillFormat = m_drillFormat->GetSelection() == 0 ? FABRICATION_DRILL_FORMAT::GERBER_X2
                                                             : FABRICATION_DRILL_FORMAT::EXCELLON;
    return options;
}


/**
 * Validate that the dialog describes at least one writable output.
 */
bool DIALOG_FABRICATION_PACKAGE::TransferDataFromWindow()
{
    FABRICATION_PACKAGE_OPTIONS options = GetOptions();

    // A combined exporter with no selected output is almost certainly accidental
    if( !options.generateGerbers && !options.generatePosition && !options.generateAssemblyPdfs
            && !options.generateBom )
    {
        wxMessageBox( _( "Select at least one fabrication output." ), GetTitle(), wxOK | wxICON_WARNING, this );
        return false;
    }

    // Require a concrete destination before starting any generation
    if( options.outputDirectory.IsEmpty() )
    {
        wxMessageBox( _( "The output directory is not configured." ), GetTitle(), wxOK | wxICON_WARNING, this );
        return false;
    }

    return true;
}


/**
 * Keep the format selector in step with its parent output checkbox.
 */
void DIALOG_FABRICATION_PACKAGE::onGerberSelectionChanged( wxCommandEvent& aEvent )
{
    m_drillFormat->Enable( m_generateGerbers->GetValue() );
    aEvent.Skip();
}
