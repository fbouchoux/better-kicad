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

#include <exporters/fabrication_package_exporter.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <base_units.h>
#include <board.h>
#include <board_design_settings.h>
#include <footprint.h>
#include <gestfich.h>
#include <geometry/shape_poly_set.h>
#include <layer_ids.h>
#include <locale_io.h>
#include <pcb_edit_frame.h>
#include <pcb_field.h>
#include <pcb_plot_params.h>
#include <pcb_plotter.h>
#include <pcb_text.h>
#include <reporter.h>
#include <settings/color_settings.h>
#include <string_utils.h>

#include <exporters/gendrill_excellon_writer.h>
#include <exporters/gendrill_gerber_writer.h>

#include <wx/datetime.h>
#include <wx/dir.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/wfstream.h>
#include <wx/wxcrt.h>
#include <wx/zipstrm.h>


namespace
{

struct TEMP_DIRECTORY
{
    wxString path;

    /**
     * Remove only the unique temporary directory created for this export.
     */
    ~TEMP_DIRECTORY()
    {
        if( !path.IsEmpty() )
            wxFileName::Rmdir( path, wxPATH_RMDIR_RECURSIVE );
    }
};


struct BOM_ROW
{
    int                   categoryOrder;
    wxString              category;
    std::vector<wxString> references;
    wxString              description;
    wxString              package;
    wxString              value;
    wxString              specification;
    wxString              manufacturer;
    wxString              stockCode;
    bool                  dnp;
};


struct TEXT_ANGLE_STATE
{
    PCB_TEXT*    text;
    EDA_ANGLE    angle;
    PCB_LAYER_ID layer;
    bool         keepUpright;
};


struct TEXT_VISIBILITY_STATE
{
    PCB_TEXT* text;
    bool      visible;
};


using BOM_KEY = std::tuple<int, wxString, wxString, wxString, wxString, wxString, wxString, wxString, bool>;


/**
 * Create a unique temporary directory and return an empty path on failure.
 */
wxString createTemporaryDirectory()
{
    wxString path = wxFileName::CreateTempFileName( wxS( "kicad-fabrication-" ) );

    if( path.IsEmpty() )
        return wxEmptyString;

    // CreateTempFileName reserves uniqueness with a file, then the exporter replaces it with a directory
    if( !wxRemoveFile( path ) || !wxFileName::Mkdir( path, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
        return wxEmptyString;

    return path;
}


/**
 * Write UTF-8 text to a file.
 */
bool writeUtf8File( const wxString& aPath, const std::string& aContents )
{
    wxFFile file( aPath, wxS( "wb" ) );

    if( !file.IsOpened() )
        return false;

    return file.Write( aContents.data(), aContents.size() ) == aContents.size() && file.Close();
}


/**
 * Quote one CSV field only when required by RFC 4180.
 */
std::string csvField( const wxString& aValue )
{
    wxString value = aValue;
    bool     quote = value.Find( ',' ) != wxNOT_FOUND || value.Find( '"' ) != wxNOT_FOUND
                     || value.Find( '\n' ) != wxNOT_FOUND || value.Find( '\r' ) != wxNOT_FOUND;

    value.Replace( wxS( "\"" ), wxS( "\"\"" ) );
    std::string utf8 = value.ToStdString( wxConvUTF8 );
    return quote ? '"' + utf8 + '"' : utf8;
}


/**
 * Normalize field names so common supplier and manufacturer aliases compare consistently.
 */
wxString normalizedFieldName( const wxString& aName )
{
    wxString normalized = aName.Lower();
    normalized.Replace( wxS( "_" ), wxS( " " ) );
    normalized.Replace( wxS( "-" ), wxS( " " ) );

    while( normalized.Replace( wxS( "  " ), wxS( " " ) ) )
    {}

    return normalized.Strip( wxString::both );
}


/**
 * Return the first matching variant-aware footprint field.
 */
wxString getFieldValue( const FOOTPRINT* aFootprint, const wxString& aVariant, std::initializer_list<wxString> aNames )
{
    std::vector<wxString> normalizedNames;

    for( const wxString& name : aNames )
        normalizedNames.push_back( normalizedFieldName( name ) );

    // Search actual fields so matching remains case-insensitive and supports aliases
    for( const PCB_FIELD* field : aFootprint->GetFields() )
    {
        wxString fieldName = normalizedFieldName( field->GetName() );

        if( std::find( normalizedNames.begin(), normalizedNames.end(), fieldName ) != normalizedNames.end() )
            return UnescapeString( aFootprint->GetFieldValueForVariant( aVariant, field->GetName() ) );
    }

    return wxEmptyString;
}


/**
 * Classify a reference designator using the categories from the legacy Excel BOM plugin.
 */
std::pair<int, wxString> categoryForReference( const wxString& aReference )
{
    wxString prefix;

    for( wxUniChar ch : aReference )
    {
        if( !wxIsalpha( ch ) )
            break;

        prefix += ch;
    }

    prefix.MakeUpper();

    if( prefix.StartsWith( wxS( "LED" ) ) || prefix.StartsWith( wxS( "D" ) ) )
        return { 4, wxS( "Diodes" ) };
    if( prefix.StartsWith( wxS( "C" ) ) )
        return { 0, wxS( "Capacitors" ) };
    if( prefix.StartsWith( wxS( "R" ) ) )
        return { 1, wxS( "Resistors" ) };
    if( prefix.StartsWith( wxS( "U" ) ) || prefix.StartsWith( wxS( "IC" ) ) )
        return { 2, wxS( "Integrated Circuits" ) };
    if( prefix.StartsWith( wxS( "Q" ) ) )
        return { 3, wxS( "Transistors" ) };
    if( prefix.StartsWith( wxS( "L" ) ) )
        return { 5, wxS( "Inductors" ) };

    return { 6, wxS( "Miscellaneous" ) };
}


/**
 * Split a simple reference such as R42 into its prefix and numeric suffix.
 */
bool splitReference( const wxString& aReference, wxString& aPrefix, long& aNumber )
{
    size_t index = 0;

    while( index < aReference.length() && wxIsalpha( aReference[index] ) )
        index++;

    if( index == 0 || index == aReference.length() )
        return false;

    wxString number = aReference.Mid( index );

    for( wxUniChar ch : number )
    {
        if( !wxIsdigit( ch ) )
            return false;
    }

    aPrefix = aReference.Left( index ).Upper();
    return number.ToLong( &aNumber );
}


/**
 * Compress consecutive references into ranges such as R1-R4.
 */
wxString compressReferences( std::vector<wxString> aReferences )
{
    std::sort( aReferences.begin(), aReferences.end(),
               []( const wxString& aLeft, const wxString& aRight )
               {
                   return StrNumCmp( aLeft, aRight, true ) < 0;
               } );
    aReferences.erase( std::unique( aReferences.begin(), aReferences.end() ), aReferences.end() );

    wxString result;

    for( size_t index = 0; index < aReferences.size(); )
    {
        wxString prefix;
        long     start = 0;

        if( !splitReference( aReferences[index], prefix, start ) )
        {
            if( !result.IsEmpty() )
                result += wxS( ", " );

            result += aReferences[index++];
            continue;
        }

        long   end = start;
        size_t next = index + 1;

        while( next < aReferences.size() )
        {
            wxString nextPrefix;
            long     nextNumber = 0;

            if( !splitReference( aReferences[next], nextPrefix, nextNumber ) || nextPrefix != prefix
                    || nextNumber != end + 1 )
                break;

            end = nextNumber;
            next++;
        }

        if( !result.IsEmpty() )
            result += wxS( ", " );

        result += prefix + wxString::Format( wxS( "%ld" ), start );

        if( end > start )
            result += wxS( "-" ) + prefix + wxString::Format( wxS( "%ld" ), end );

        index = next;
    }

    return result;
}


/**
 * Escape a string for use as XML text in an XLSX part.
 */
std::string xmlText( const wxString& aValue )
{
    wxString value;

    for( wxUniChar ch : aValue )
    {
        unsigned int code = ch.GetValue();

        if( ch == '\t' || ch == '\n' || ch == '\r' || code >= 0x20 )
            value += ch;
    }

    value.Replace( wxS( "&" ), wxS( "&amp;" ) );
    value.Replace( wxS( "<" ), wxS( "&lt;" ) );
    value.Replace( wxS( ">" ), wxS( "&gt;" ) );
    value.Replace( wxS( "\"" ), wxS( "&quot;" ) );
    value.Replace( wxS( "'" ), wxS( "&apos;" ) );
    return value.ToStdString( wxConvUTF8 );
}


/**
 * Build one inline-string XLSX cell.
 */
std::string stringCell( int aRow, char aColumn, const wxString& aValue, int aStyle )
{
    std::string reference( 1, aColumn );
    reference += std::to_string( aRow );
    return "<c r=\"" + reference + "\" s=\"" + std::to_string( aStyle )
           + "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">" + xmlText( aValue )
           + "</t></is></c>";
}


/**
 * Build one numeric XLSX cell.
 */
std::string numberCell( int aRow, char aColumn, int aValue, int aStyle )
{
    std::string reference( 1, aColumn );
    reference += std::to_string( aRow );
    return "<c r=\"" + reference + "\" s=\"" + std::to_string( aStyle ) + "\"><v>"
           + std::to_string( aValue ) + "</v></c>";
}


/**
 * Add an in-memory text part to a ZIP stream.
 */
bool addZipText( wxZipOutputStream& aZip, const wxString& aName, const std::string& aContents )
{
    if( !aZip.PutNextEntry( aName ) )
        return false;

    aZip.Write( aContents.data(), aContents.size() );
    return aZip.IsOk();
}


/**
 * Collect and group variant-aware board fields for the formatted BOM.
 */
std::vector<BOM_ROW> buildBomRows( BOARD* aBoard )
{
    std::map<BOM_KEY, std::vector<wxString>> groups;
    wxString                                  variant = aBoard->GetCurrentVariant();

    // Keep DNP footprints visible while omitting footprints explicitly excluded from the BOM
    for( const FOOTPRINT* footprint : aBoard->Footprints() )
    {
        if( footprint->GetExcludedFromBOMForVariant( variant ) )
            continue;

        wxString reference = footprint->Reference().GetShownText( false );
        auto [categoryOrder, category] = categoryForReference( reference );
        wxString description = getFieldValue( footprint, variant, { wxS( "Description" ) } );
        wxString value = getFieldValue( footprint, variant, { wxS( "Value" ) } );
        wxString specification = getFieldValue( footprint, variant, { wxS( "Spec" ), wxS( "Specification" ), wxS( "Specifications" ) } );
        wxString manufacturer = getFieldValue( footprint, variant, { wxS( "Manufacturer" ), wxS( "MFR" ), wxS( "Manufacturer Name" ) } );
        wxString stockCode = getFieldValue( footprint, variant, { wxS( "Stock Code" ), wxS( "StockCode" ), wxS( "Supplier Part" ), wxS( "Supplier Part Number" ), wxS( "LCSC Part #" ), wxS( "LCSC Part Number" ), wxS( "LCSC" ) } );
        wxString package = footprint->GetFPID().GetLibItemName().wx_str();
        bool     dnp = footprint->GetDNPForVariant( variant );

        if( dnp )
        {
            manufacturer = wxS( "--" );
            stockCode = wxS( "--" );
        }

        BOM_KEY key = { categoryOrder, category, description, package, value, specification, manufacturer, stockCode, dnp };
        groups[key].push_back( reference );
    }

    std::vector<BOM_ROW> rows;

    // Turn the grouped map into display rows while retaining natural reference ordering
    for( auto& [key, references] : groups )
    {
        auto& [categoryOrder, category, description, package, value, specification, manufacturer, stockCode, dnp] = key;
        std::sort( references.begin(), references.end(),
                   []( const wxString& aLeft, const wxString& aRight )
                   {
                       return StrNumCmp( aLeft, aRight, true ) < 0;
                   } );
        references.erase( std::unique( references.begin(), references.end() ), references.end() );
        rows.push_back( { categoryOrder, category, references, description, package, value, specification, manufacturer, stockCode, dnp } );
    }

    std::sort( rows.begin(), rows.end(),
               []( const BOM_ROW& aLeft, const BOM_ROW& aRight )
               {
                   if( aLeft.categoryOrder != aRight.categoryOrder )
                       return aLeft.categoryOrder < aRight.categoryOrder;

                   int descriptionCompare = aLeft.description.CmpNoCase( aRight.description );

                   if( descriptionCompare != 0 )
                       return descriptionCompare < 0;
                   if( aLeft.dnp != aRight.dnp )
                       return !aLeft.dnp;

                   return StrNumCmp( aLeft.references.front(), aRight.references.front(), true ) < 0;
               } );
    return rows;
}


/**
 * Write a dependency-free XLSX workbook containing the grouped board BOM.
 */
bool writeBomWorkbook( BOARD* aBoard, const wxString& aPath, wxString& aError )
{
    const wxString headers[] = {
        wxS( "Category" ), wxS( "Quantity" ), wxS( "References" ), wxS( "Description" ),
        wxS( "PCB package" ), wxS( "Value" ), wxS( "Specification" ), wxS( "Manufacturer" ),
        wxS( "Stock Code" )
    };
    std::vector<BOM_ROW> rows = buildBomRows( aBoard );

    // Build the worksheet with frozen headers, filters and the plugin's column sizing
    std::string sheetRows = "<row r=\"1\">";

    for( int column = 0; column < 9; column++ )
        sheetRows += stringCell( 1, static_cast<char>( 'A' + column ), headers[column], 1 );

    sheetRows += "</row>";

    for( size_t index = 0; index < rows.size(); index++ )
    {
        const BOM_ROW& row = rows[index];
        int            rowNumber = static_cast<int>( index ) + 2;
        int            stringStyle = row.dnp ? 2 : 0;
        int            numberStyle = row.dnp ? 4 : 3;
        sheetRows += "<row r=\"" + std::to_string( rowNumber ) + "\">";
        sheetRows += stringCell( rowNumber, 'A', row.category, stringStyle );
        sheetRows += numberCell( rowNumber, 'B', static_cast<int>( row.references.size() ), numberStyle );
        sheetRows += stringCell( rowNumber, 'C', compressReferences( row.references ), stringStyle );
        sheetRows += stringCell( rowNumber, 'D', row.description, stringStyle );
        sheetRows += stringCell( rowNumber, 'E', row.package, stringStyle );
        sheetRows += stringCell( rowNumber, 'F', row.value, stringStyle );
        sheetRows += stringCell( rowNumber, 'G', row.specification, stringStyle );
        sheetRows += stringCell( rowNumber, 'H', row.manufacturer, stringStyle );
        sheetRows += stringCell( rowNumber, 'I', row.stockCode, stringStyle );
        sheetRows += "</row>";
    }

    int lastRow = std::max( 1, static_cast<int>( rows.size() ) + 1 );
    std::string lastReference = "I" + std::to_string( lastRow );
    std::string sheetXml = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
                           "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
                           "<dimension ref=\"A1:" + lastReference + "\"/>"
                           "<sheetViews><sheetView workbookViewId=\"0\"><pane ySplit=\"1\" topLeftCell=\"A2\" activePane=\"bottomLeft\" state=\"frozen\"/></sheetView></sheetViews>"
                           "<sheetFormatPr defaultRowHeight=\"15\"/>"
                           "<cols><col min=\"1\" max=\"1\" width=\"18\" customWidth=\"1\"/>"
                           "<col min=\"2\" max=\"2\" width=\"10\" customWidth=\"1\"/>"
                           "<col min=\"3\" max=\"3\" width=\"30\" customWidth=\"1\"/>"
                           "<col min=\"4\" max=\"4\" width=\"42\" customWidth=\"1\"/>"
                           "<col min=\"5\" max=\"5\" width=\"30\" customWidth=\"1\"/>"
                           "<col min=\"6\" max=\"6\" width=\"22\" customWidth=\"1\"/>"
                           "<col min=\"7\" max=\"7\" width=\"26\" customWidth=\"1\"/>"
                           "<col min=\"8\" max=\"8\" width=\"28\" customWidth=\"1\"/>"
                           "<col min=\"9\" max=\"9\" width=\"26\" customWidth=\"1\"/></cols>"
                           "<sheetData>" + sheetRows + "</sheetData><autoFilter ref=\"A1:" + lastReference
                           + "\"/></worksheet>";

    const std::string stylesXml = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><fonts count="2"><font><sz val="11"/><name val="Calibri"/><family val="2"/></font><font><b/><color rgb="FFFFFFFF"/><sz val="11"/><name val="Calibri"/><family val="2"/></font></fonts><fills count="4"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill><fill><patternFill patternType="solid"><fgColor rgb="FF1F4E78"/><bgColor indexed="64"/></patternFill></fill><fill><patternFill patternType="solid"><fgColor rgb="FFFFC7CE"/><bgColor indexed="64"/></patternFill></fill></fills><borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders><cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs><cellXfs count="5"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/><xf numFmtId="0" fontId="1" fillId="2" borderId="0" xfId="0" applyFill="1" applyFont="1"/><xf numFmtId="0" fontId="0" fillId="3" borderId="0" xfId="0" applyFill="1"/><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0" applyAlignment="1"><alignment horizontal="left"/></xf><xf numFmtId="0" fontId="0" fillId="3" borderId="0" xfId="0" applyFill="1" applyAlignment="1"><alignment horizontal="left"/></xf></cellXfs><cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles></styleSheet>)";
    const std::string workbookXml = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="BOM" sheetId="1" r:id="rId1"/></sheets></workbook>)";
    const std::string workbookRelationships = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/></Relationships>)";
    const std::string rootRelationships = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties" Target="docProps/core.xml"/><Relationship Id="rId3" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/extended-properties" Target="docProps/app.xml"/></Relationships>)";
    const std::string contentTypes = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/><Override PartName="/docProps/core.xml" ContentType="application/vnd.openxmlformats-package.core-properties+xml"/><Override PartName="/docProps/app.xml" ContentType="application/vnd.openxmlformats-officedocument.extended-properties+xml"/></Types>)";
    const std::string appXml = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<Properties xmlns="http://schemas.openxmlformats.org/officeDocument/2006/extended-properties" xmlns:vt="http://schemas.openxmlformats.org/officeDocument/2006/docPropsVTypes"><Application>KiCad Fabrication Export</Application></Properties>)";

    wxString timestamp = wxDateTime::Now().ToUTC().FormatISOCombined( 'T' ) + wxS( "Z" );
    std::string coreXml = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
                          "<cp:coreProperties xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:dcterms=\"http://purl.org/dc/terms/\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"><dc:creator>KiCad Fabrication Export</dc:creator><cp:lastModifiedBy>KiCad Fabrication Export</cp:lastModifiedBy><dcterms:created xsi:type=\"dcterms:W3CDTF\">"
                          + xmlText( timestamp ) + "</dcterms:created><dcterms:modified xsi:type=\"dcterms:W3CDTF\">"
                          + xmlText( timestamp ) + "</dcterms:modified></cp:coreProperties>";

    // Write the Open Packaging Convention parts directly into the XLSX ZIP container
    if( wxFileExists( aPath ) )
        wxRemoveFile( aPath );

    wxFFileOutputStream output( aPath );
    wxZipOutputStream   zip( output, -1, wxConvUTF8 );
    bool success = output.IsOk()
                   && addZipText( zip, wxS( "[Content_Types].xml" ), contentTypes )
                   && addZipText( zip, wxS( "_rels/.rels" ), rootRelationships )
                   && addZipText( zip, wxS( "docProps/core.xml" ), coreXml )
                   && addZipText( zip, wxS( "docProps/app.xml" ), appXml )
                   && addZipText( zip, wxS( "xl/workbook.xml" ), workbookXml )
                   && addZipText( zip, wxS( "xl/_rels/workbook.xml.rels" ), workbookRelationships )
                   && addZipText( zip, wxS( "xl/styles.xml" ), stylesXml )
                   && addZipText( zip, wxS( "xl/worksheets/sheet1.xml" ), sheetXml );
    success = zip.Close() && success;

    if( !success )
        aError = wxString::Format( _( "Could not write Excel BOM '%s'." ), aPath );

    return success;
}


/**
 * Generate a JLCPCB-compatible combined position CSV from the live board.
 */
bool writePositionFile( BOARD* aBoard, const wxString& aPath, wxString& aError )
{
    std::vector<const FOOTPRINT*> footprints;
    wxString                      variant = aBoard->GetCurrentVariant();
    LOCALE_IO                     locale;

    // Position-file exclusion is independent of the BOM and DNP flags in the legacy plugin
    for( const FOOTPRINT* footprint : aBoard->Footprints() )
    {
        if( !footprint->GetExcludedFromPosFilesForVariant( variant ) )
            footprints.push_back( footprint );
    }

    std::sort( footprints.begin(), footprints.end(),
               []( const FOOTPRINT* aLeft, const FOOTPRINT* aRight )
               {
                   if( aLeft->GetLayer() != aRight->GetLayer() )
                       return aLeft->GetLayer() > aRight->GetLayer();

                   return StrNumCmp( aLeft->GetReference(), aRight->GetReference(), true ) < 0;
               } );

    std::string contents = "Designator,Mid X,Mid Y,Rotation,Layer\n";

    for( const FOOTPRINT* footprint : footprints )
    {
        VECTOR2I position = footprint->GetPosition();
        wxString x = wxString::Format( wxS( "%.6f" ), position.x / pcbIUScale.IU_PER_MM );
        wxString y = wxString::Format( wxS( "%.6f" ), -position.y / pcbIUScale.IU_PER_MM );
        wxString rotation = wxString::Format( wxS( "%.6f" ), footprint->GetOrientation().AsDegrees() );
        wxString side = footprint->GetLayer() == F_Cu ? wxS( "Top" ) : wxS( "Bottom" );
        contents += csvField( footprint->Reference().GetShownText( false ) ) + ',' + csvField( x ) + ','
                    + csvField( y ) + ',' + csvField( rotation ) + ',' + csvField( side ) + '\n';
    }

    if( !writeUtf8File( aPath, contents ) )
    {
        aError = wxString::Format( _( "Could not write pick-and-place file '%s'." ), aPath );
        return false;
    }

    return true;
}


/**
 * Return a consistent readable angle for a placement designator.
 */
EDA_ANGLE assemblyReferenceAngle( const PCB_TEXT& aText, bool aFront, bool aForceHorizontal )
{
    if( aForceHorizontal )
        return ANGLE_0;

    EDA_ANGLE angle = aText.GetDrawRotation();
    angle.Normalize90();

    if( std::abs( angle.AsDegrees() ) > 45.0 )
        return aFront ? ANGLE_90 : -ANGLE_90;

    return ANGLE_0;
}


/**
 * Temporarily normalize the reference designators plotted on one assembly drawing.
 */
std::vector<TEXT_ANGLE_STATE> normalizeAssemblyReferences( BOARD* aBoard, bool aFront )
{
    std::vector<TEXT_ANGLE_STATE> states;
    LSET                          assemblyLayers( { aFront ? F_Mask : B_Mask, aFront ? F_SilkS : B_SilkS, User_1, Edge_Cuts } );
    PCB_LAYER_ID                  fabricationLayer = aFront ? F_Fab : B_Fab;
    PCB_LAYER_ID                  silkscreenLayer = aFront ? F_SilkS : B_SilkS;

    // Move Fab-layer references onto Silk for this plot, then normalize their orientation
    for( FOOTPRINT* footprint : aBoard->Footprints() )
    {
        PCB_FIELD&   reference = footprint->Reference();
        PCB_LAYER_ID originalLayer = reference.GetLayer();
        bool         testPoint = footprint->GetReference().Upper().StartsWith( wxS( "TP" ) );

        if( originalLayer == fabricationLayer )
            reference.SetLayer( silkscreenLayer );

        if( assemblyLayers[reference.GetLayer()] )
        {
            states.push_back( { &reference, reference.GetTextAngle(), originalLayer, reference.IsKeepUpright() } );
            reference.SetKeepUpright( false );
            reference.SetTextAngle( assemblyReferenceAngle( reference, aFront, testPoint ) );
        }

        // Footprint graphics can contain extra ${REFERENCE} text items instead of the reference field
        for( BOARD_ITEM* item : footprint->GraphicalItems() )
        {
            PCB_TEXT* text = dynamic_cast<PCB_TEXT*>( item );

            if( !text || text->GetText() != wxS( "${REFERENCE}" ) )
                continue;

            PCB_LAYER_ID proxyLayer = text->GetLayer();

            if( proxyLayer == fabricationLayer )
                text->SetLayer( silkscreenLayer );

            if( assemblyLayers[text->GetLayer()] )
            {
                states.push_back( { text, text->GetTextAngle(), proxyLayer, text->IsKeepUpright() } );
                text->SetKeepUpright( false );
                text->SetTextAngle( assemblyReferenceAngle( *text, aFront, testPoint ) );
            }
        }
    }

    return states;
}


/**
 * Restore reference designators after an assembly drawing has been plotted.
 */
void restoreAssemblyReferences( const std::vector<TEXT_ANGLE_STATE>& aStates )
{
    for( const TEXT_ANGLE_STATE& state : aStates )
    {
        state.text->SetTextAngle( state.angle );
        state.text->SetLayer( state.layer );
        state.text->SetKeepUpright( state.keepUpright );
    }
}


/**
 * Hide every footprint text except reference designators for an assembly drawing.
 */
std::vector<TEXT_VISIBILITY_STATE> hideNonReferenceText( BOARD* aBoard )
{
    std::vector<TEXT_VISIBILITY_STATE> states;

    for( FOOTPRINT* footprint : aBoard->Footprints() )
    {
        // Values and custom fields are not placement designators
        for( PCB_FIELD* field : footprint->GetFields() )
        {
            if( field->IsReference() )
                continue;

            states.push_back( { field, field->IsVisible() } );
            field->SetVisible( false );
        }

        // Keep only graphical text items that explicitly resolve to the reference
        for( BOARD_ITEM* item : footprint->GraphicalItems() )
        {
            PCB_TEXT* text = dynamic_cast<PCB_TEXT*>( item );

            if( !text || text->GetText() == wxS( "${REFERENCE}" ) )
                continue;

            states.push_back( { text, text->IsVisible() } );
            text->SetVisible( false );
        }
    }

    return states;
}


/**
 * Restore footprint text visibility after an assembly drawing has been plotted.
 */
void restoreTextVisibility( const std::vector<TEXT_VISIBILITY_STATE>& aStates )
{
    for( const TEXT_VISIBILITY_STATE& state : aStates )
        state.text->SetVisible( state.visible );
}


/**
 * Plot one side of the assembly drawing with the legacy plugin's color palette.
 */
bool plotAssemblySide( PCB_EDIT_FRAME* aFrame, COLOR_SETTINGS& aColors, const wxString& aPath, bool aFront, wxString& aError )
{
    BOARD* board = aFrame->GetBoard();

    // Use the physical outline for both the PDF media size and its plot origin
    BOX2I          boardBox = board->ComputeBoundingBox( false, false );
    SHAPE_POLY_SET boardOutlines;

    if( board->GetBoardPolygonOutlines( boardOutlines, false ) && boardOutlines.OutlineCount() > 0 )
        boardBox = boardOutlines.BBox();

    PAGE_INFO pageInfo = board->GetPageSettings();
    PAGE_INFO assemblyPage = pageInfo;
    VECTOR2I  auxOrigin = board->GetDesignSettings().GetAuxOrigin();

    assemblyPage.SetWidthMils( boardBox.GetWidth() / pcbIUScale.IU_PER_MILS );
    assemblyPage.SetHeightMils( boardBox.GetHeight() / pcbIUScale.IU_PER_MILS );
    board->SetPageSettings( assemblyPage );
    board->GetDesignSettings().SetAuxOrigin( boardBox.GetOrigin() );

    // Normalize reference angles and hide all non-reference footprint text for this plot
    std::vector<TEXT_ANGLE_STATE>      angleStates = normalizeAssemblyReferences( board, aFront );
    std::vector<TEXT_VISIBILITY_STATE> visibilityStates = hideNonReferenceText( board );

    PCB_PLOT_PARAMS options = aFrame->GetPlotSettings();
    options.SetFormat( PLOT_FORMAT::PDF );
    options.SetColorSettings( &aColors );
    options.SetBlackAndWhite( false );
    options.SetPDFBackgroundColor( COLOR4D( 1.0, 1.0, 1.0, 1.0 ) );
    options.SetDrillMarksType( DRILL_MARKS::NO_DRILL_SHAPE );
    options.SetScale( 1.0 );
    options.SetAutoScale( false );
    options.SetPlotFrameRef( false );
    options.SetPlotFPText( true );
    options.SetPlotReference( true );
    options.SetPlotValue( false );
    options.SetSubtractMaskFromSilk( false );
    options.SetMirror( !aFront );
    options.SetUseAuxOrigin( true );
    options.m_PDFFrontFPPropertyPopups = false;
    options.m_PDFBackFPPropertyPopups = false;
    options.m_PDFSingle = false;

    // Single-file plots take every overlaid layer from the main sequence
    LSEQ layers = { aFront ? F_Mask : B_Mask, aFront ? F_SilkS : B_SilkS, User_1, Edge_Cuts };
    WX_STRING_REPORTER reporter;
    PCB_PLOTTER        plotter( board, &reporter, options );
    bool               success = plotter.Plot( aPath, layers, LSEQ(), false, true );

    // Never leave the editor's page, origin, visibility or reference angles changed by an export
    restoreTextVisibility( visibilityStates );
    restoreAssemblyReferences( angleStates );
    board->SetPageSettings( pageInfo );
    board->GetDesignSettings().SetAuxOrigin( auxOrigin );

    if( !success )
    {
        aError = reporter.GetMessages();

        if( aError.IsEmpty() )
            aError = wxString::Format( _( "Could not write assembly drawing '%s'." ), aPath );

        return false;
    }

    return true;
}


/**
 * Generate the two colored assembly drawings.
 */
bool writeAssemblyPdfs( PCB_EDIT_FRAME* aFrame, const wxString& aOutputDirectory, std::vector<wxString>& aFiles, wxString& aError )
{
    BOARD*          board = aFrame->GetBoard();
    COLOR_SETTINGS colors( *aFrame->GetColorSettings() );
    COLOR4D         purple( 127.0 / 255.0, 0.0, 127.0 / 255.0, 1.0 );
    COLOR4D         gold( 246.0 / 255.0, 199.0 / 255.0, 113.0 / 255.0, 1.0 );

    // Draw component silkscreen outlines in purple and solder-mask openings in gold
    colors.SetColor( F_SilkS, purple );
    colors.SetColor( B_SilkS, purple );
    colors.SetColor( User_1, purple );
    colors.SetColor( F_Mask, gold );
    colors.SetColor( B_Mask, gold );
    colors.SetColor( Edge_Cuts, purple );

    wxFileName boardFile( board->GetFileName() );
    wxString   topPath = wxFileName( aOutputDirectory, boardFile.GetName() + wxS( "_ASSEMBLY_TOP.pdf" ) ).GetFullPath();
    wxString   bottomPath = wxFileName( aOutputDirectory, boardFile.GetName() + wxS( "_ASSEMBLY_BOTTOM.pdf" ) ).GetFullPath();

    if( !plotAssemblySide( aFrame, colors, topPath, true, aError )
            || !plotAssemblySide( aFrame, colors, bottomPath, false, aError ) )
        return false;

    aFiles.push_back( topPath );
    aFiles.push_back( bottomPath );
    return true;
}


/**
 * Generate the selected Gerbers and drills, then package them into a ZIP archive.
 */
bool writeGerberArchive( PCB_EDIT_FRAME* aFrame, const FABRICATION_PACKAGE_OPTIONS& aOptions, const wxString& aArchivePath, wxString& aError )
{
    BOARD*          board = aFrame->GetBoard();
    TEMP_DIRECTORY temporaryDirectory{ createTemporaryDirectory() };

    if( temporaryDirectory.path.IsEmpty() )
    {
        aError = _( "Could not create a temporary directory for Gerber generation." );
        return false;
    }

    // Match the fabrication plugin's copper, paste, silk, mask, fab, User.1 and outline layer set
    LSET allowedLayers = LSET::AllCuMask() | LSET( { F_Paste, B_Paste, F_SilkS, B_SilkS, F_Mask, B_Mask, F_Fab, B_Fab, User_1, Edge_Cuts } );
    LSET layers = board->GetEnabledLayers() & allowedLayers;

    if( layers.none() )
    {
        aError = _( "No enabled fabrication layers were found." );
        return false;
    }

    PCB_PLOT_PARAMS plotOptions = aFrame->GetPlotSettings();
    plotOptions.SetFormat( PLOT_FORMAT::GERBER );
    plotOptions.SetColorSettings( aFrame->GetColorSettings() );
    plotOptions.SetUseGerberX2format( aOptions.drillFormat == FABRICATION_DRILL_FORMAT::GERBER_X2 );
    plotOptions.SetIncludeGerberNetlistInfo( aOptions.drillFormat == FABRICATION_DRILL_FORMAT::GERBER_X2 );
    plotOptions.SetCreateGerberJobFile( true );
    plotOptions.SetUseGerberProtelExtensions( false );
    plotOptions.SetUseAuxOrigin( false );

    WX_STRING_REPORTER reporter;
    PCB_PLOTTER        plotter( board, &reporter, plotOptions );

    if( !plotter.Plot( temporaryDirectory.path, layers.SeqStackupForPlotting(), LSEQ(), false, false ) )
    {
        aError = reporter.GetMessages();

        if( aError.IsEmpty() )
            aError = _( "Gerber generation failed." );

        return false;
    }

    // Pair Gerber X2 artwork with Gerber drills and conventional artwork with Excellon drills
    bool drillSuccess = false;

    if( aOptions.drillFormat == FABRICATION_DRILL_FORMAT::GERBER_X2 )
    {
        GERBER_WRITER drillWriter( board );
        drillWriter.SetFormat( plotOptions.GetGerberPrecision() );
        drillWriter.SetOptions( VECTOR2I( 0, 0 ) );
        drillSuccess = drillWriter.CreateDrillandMapFilesSet( temporaryDirectory.path, true, false, false, &reporter );
    }
    else
    {
        EXCELLON_WRITER drillWriter( board );
        drillWriter.SetFormat( true, EXCELLON_WRITER::DECIMAL_FORMAT, 3, 3 );
        drillWriter.SetOptions( false, false, VECTOR2I( 0, 0 ), false );
        drillWriter.SetRouteModeForOvalHoles( true );
        drillSuccess = drillWriter.CreateDrillandMapFilesSet( temporaryDirectory.path, true, false, &reporter );
    }

    if( !drillSuccess )
    {
        aError = reporter.GetMessages();

        if( aError.IsEmpty() )
            aError = _( "Drill file generation failed." );

        return false;
    }

    // Store generated files at the root of the final archive
    if( wxFileExists( aArchivePath ) )
        wxRemoveFile( aArchivePath );

    wxFFileOutputStream output( aArchivePath );
    wxZipOutputStream   zip( output, -1, wxConvUTF8 );
    wxString            zipErrors;
    bool success = output.IsOk() && AddDirectoryToZip( zip, temporaryDirectory.path, zipErrors );
    success = zip.Close() && success;

    if( !success )
    {
        aError = zipErrors.IsEmpty() ? wxString::Format( _( "Could not write Gerber archive '%s'." ), aArchivePath )
                                     : zipErrors;
        return false;
    }

    return true;
}

} // namespace


/**
 * Construct an exporter for the active PCB Editor frame.
 */
FABRICATION_PACKAGE_EXPORTER::FABRICATION_PACKAGE_EXPORTER( PCB_EDIT_FRAME* aFrame ) :
        m_frame( aFrame )
{
}


/**
 * Generate every selected fabrication output from the active board.
 */
bool FABRICATION_PACKAGE_EXPORTER::Export( const FABRICATION_PACKAGE_OPTIONS& aOptions, std::vector<wxString>& aGeneratedFiles, wxString& aError )
{
    BOARD* board = m_frame ? m_frame->GetBoard() : nullptr;

    if( !board || board->GetFileName().IsEmpty() )
    {
        aError = _( "The PCB must be saved before exporting fabrication files." );
        return false;
    }

    // Create the shared destination once before any exporter writes to it
    if( !wxFileName::DirExists( aOptions.outputDirectory )
            && !wxFileName::Mkdir( aOptions.outputDirectory, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
    {
        aError = wxString::Format( _( "Could not create output directory '%s'." ), aOptions.outputDirectory );
        return false;
    }

    wxFileName outputDirectory( aOptions.outputDirectory, wxEmptyString );

    if( !outputDirectory.IsDirWritable() )
    {
        aError = wxString::Format( _( "Output directory '%s' is not writable." ), aOptions.outputDirectory );
        return false;
    }

    wxFileName boardFile( board->GetFileName() );
    wxString   stem = boardFile.GetName();

    // Generate each selected family independently and stop on the first actionable error
    if( aOptions.generateGerbers )
    {
        wxString path = wxFileName( aOptions.outputDirectory, stem + wxS( "_Gerbers.zip" ) ).GetFullPath();

        if( !writeGerberArchive( m_frame, aOptions, path, aError ) )
            return false;

        aGeneratedFiles.push_back( path );
    }

    if( aOptions.generatePosition )
    {
        wxString path = wxFileName( aOptions.outputDirectory, stem + wxS( "_PickAndPlace.csv" ) ).GetFullPath();

        if( !writePositionFile( board, path, aError ) )
            return false;

        aGeneratedFiles.push_back( path );
    }

    if( aOptions.generateAssemblyPdfs
            && !writeAssemblyPdfs( m_frame, aOptions.outputDirectory, aGeneratedFiles, aError ) )
        return false;

    if( aOptions.generateBom )
    {
        wxString path = wxFileName( aOptions.outputDirectory, stem + wxS( "_BOM.xlsx" ) ).GetFullPath();

        if( !writeBomWorkbook( board, path, aError ) )
            return false;

        aGeneratedFiles.push_back( path );
    }

    return true;
}
