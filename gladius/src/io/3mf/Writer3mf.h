/**
 * @file Writer3mf.h
 * @brief This file contains the declaration of the Writer3mf class, which is responsible for saving
 * documents and functions to 3MF files.
 */

#pragma once

#include "EventLogger.h"
#include "io/3mf/Writer3mfBase.h"
#include "io/3mf/SaveSnapshot.h"
#include "nodes/types.h"

#include <lib3mf_implicit.hpp>

#include <filesystem>
#include <map>

namespace gladius
{
    class Document;

    namespace nodes
    {
        class Model;
    }
}

namespace Lib3MF
{
    class CModel;
    typedef std::shared_ptr<CModel> PModel;

    class CImplicitFunction;
    typedef std::shared_ptr<CImplicitFunction> PImplicitFunction;
}

namespace gladius::io
{

    /**
     * Converts a Matrix4x4 type to Lib3MF's sMatrix4x4 type.
     *
     * @param mat The Matrix4x4 object to be converted.
     * @return The converted sMatrix4x4 object.
     */
    Lib3MF::sMatrix4x4 convertMatrix4x4(gladius::nodes::Matrix4x4 const & mat);

    /**
     * @brief Represents a pointer to an Implicit Function in the Lib3MF library.
     */
    Lib3MF::PImplicitFunction findExistingFunction(Lib3MF::PModel model3mf,
                                                   gladius::nodes::Model const & function);

    /**
     * @class Writer3mf
     * @brief The Writer3mf class is responsible for saving documents and functions to 3MF files.
     */
    class Writer3mf : public Writer3mfBase
    {
      public:
        /**
         * @brief Constructs a Writer3mf object with the specified logger.
         * @param logger The logger to be used for logging events.
         */
        explicit Writer3mf(events::SharedLogger logger);

        /**
         * @brief Saves the document to a 3MF file with the specified filename.
         * @param filename The path to the output 3MF file.
         * @param doc The document to be saved.
         */
        void save(std::filesystem::path const & filename,
                  Document const & doc,
                  bool writeThumbnail = true);

        /**
         * @brief Saves an independent snapshot without accessing the live document.
         * @return true when the package was written successfully.
         */
        bool save(std::filesystem::path const & filename,
            SaveSnapshot const & snapshot,
            bool writeThumbnail = false);

        /// @brief Attaches PNG bytes to a snapshot-owned Lib3MF model.
        bool attachThumbnail(Lib3MF::PModel model3mf,
                             std::vector<Lib3MF_uint8> const & pngData)
        {
            return Writer3mfBase::attachThumbnail(model3mf, pngData);
        }

        /**
         * @brief Saves the function to a 3MF file with the specified filename.
         * @param filename The path to the output 3MF file.
         * @param function The function to be saved.
         */
        void saveFunction(std::filesystem::path const & filename, gladius::nodes::Model & function);

        /**
         * @brief Updates the 3MF model based on the document.
         * @param doc The document to be updated.
         */
        void updateModel(Document const & doc);

        /// @brief Updates a Lib3MF model from an independent save snapshot.
        void updateModel(SaveSnapshot const & snapshot);

        /**
         * @brief Updates a Lib3MF model from an assembly, returning false if any function failed.
         * @param model3mf Target 3MF model to mutate.
         * @param assembly Source assembly containing the implicit functions.
         * @return true when all eligible functions were serialized without error.
         */
        [[nodiscard]] bool tryUpdateModel(Lib3MF::PModel model3mf,
                                          nodes::Assembly const & assembly);

      private:
        /**
         * @brief Adds the function to the 3MF model.
         * @param model The model to which the function will be added.
         * @param model3mf The 3MF model.
         * @param function Implicit function which was created upfront. A new one is added when
         *                 this is empty.
         */
        void addFunctionTo3mf(gladius::nodes::Model & model,
                              Lib3MF::PModel model3mf,
                              Lib3MF::PImplicitFunction const & function = {});

        /**
         * @brief Fills the function data in the 3MF model.
         * @param function The function to be filled.
         * @param model The model in which the function data will be filled.
         * @param model3mf The 3MF model.
         */
        void fillFunction(Lib3MF::PImplicitFunction function,
                          gladius::nodes::Model & model,
                          Lib3MF::PModel model3mf);

        void updateModel(Lib3MF::PModel model3mf, nodes::Assembly const & assembly);

        /**
         * @brief Adds an implicit function for every assembly function which has no 3MF resource yet.
         *
         * Lib3MF assigns the resource ids of newly added functions itself, therefore the ids of the
         * assembly cannot be reproduced. Functions are written in ascending assembly id order, so a
         * function which is called by a lower id function would not exist yet while that caller is
         * written. Pre-creating all missing functions resolves every resource reference, no matter
         * in which order the functions are filled.
         *
         * @return Mapping of assembly resource id to the according 3MF function.
         */
        std::map<nodes::ResourceId, Lib3MF::PImplicitFunction>
        createMissingFunctions(Lib3MF::PModel model3mf,
                               std::vector<std::shared_ptr<nodes::Model>> const & functions);

        std::map<nodes::ResourceId, Lib3MF::PImplicitFunction> m_implicitFunctions;
    };

    /**
     * @brief Saves the document to a 3MF file with the specified filename.
     * @param filename The path to the output 3MF file.
     * @param doc The document to be saved.
     * @param writeThumbnail Whether to write the thumbnail or not.
     */
    void saveTo3mfFile(std::filesystem::path const & filename,
                       Document const & doc,
                       bool writeThumbnail = true);

    /**
     * @brief Saves the function to a 3MF file with the specified filename.
     * @param filename The path to the output 3MF file.
     * @param function The function to be saved.
     */
    void saveFunctionTo3mfFile(std::filesystem::path const & filename,
                               gladius::nodes::Model & function);
}