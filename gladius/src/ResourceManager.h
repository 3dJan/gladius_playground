#pragma once
#include "ImageRGBA.h"
#include "MeshVoxelGridManager.h"
#include "Primitives.h"
#include "ResourceKey.h"
#include "types.h"

#include <fmt/format.h>
#if defined(GLADIUS_ENABLE_OPENVDB)
#include <openvdb/Grid.h>
#endif

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

namespace gladius
{
    namespace vdb
    {
        struct TriangleMesh;
    }

    namespace io
    {
        class ImageStack;
    }

    struct SpatialMeshData;
    struct MeshSdfEvaluationConfig;
    struct NanoVdbBuildPolicy;
    class Mesh;
    class ResourceContext;
    class ImageStackOCLBuffer;
    class BeamLatticeResource;

    using TextureBuffer = ImageImpl<cl_float4>;

    struct ImageObject
    {
        std::string name;
        std::shared_ptr<TextureBuffer> texture;
    };

    class IResource
    {
      public:
        virtual ~IResource() = default;

        /**
         * \brief
         * \return true if a resource has been loaded and rewiring the buffer might be
         * necessary
         */
        virtual bool load() = 0;
        virtual void write(Primitives & primitives) = 0;

        virtual std::filesystem::path getFilename() = 0;
        virtual int getStartIndex() const = 0;
        virtual int getEndIndex() const = 0;

        virtual bool isInUse() const = 0;
        virtual void setInUse(bool inUse) = 0;

      private:
    };

    using ResourceMap = std::unordered_map<ResourceKey, std::unique_ptr<IResource>>;

    class ResourceBase : public IResource
    {
      public:
        explicit ResourceBase(ResourceKey key)
            : m_filename(key.getFilename().value_or(std::filesystem::path{}))
        {
        }

        std::filesystem::path getFilename() override
        {
            return m_filename;
        }

        int getStartIndex() const override
        {
            return m_startIndex;
        }

        int getEndIndex() const override
        {
            return m_endIndex;
        }

        bool load() override
        {
            if (m_alreadyLoaded)
            {
                return false;
            }
            loadImpl();
            m_alreadyLoaded = true;
            return true;
        }

        /// Force a re-load: clears the "already loaded" flag and re-runs
        /// loadImpl(). Use after configuration changes that require the
        /// payload to be regenerated.
        bool reload()
        {
            m_alreadyLoaded = false;
            return load();
        }

        void write(Primitives & primitives) override
        {
            m_startIndex = static_cast<int>(primitives.primitives.getSize());
            primitives.add(m_payloadData);
            m_endIndex = static_cast<int>(primitives.primitives.getSize());
        }

        bool isInUse() const override
        {
            return m_inUse;
        }

        void setInUse(bool inUse) override
        {
            m_inUse = inUse;
        }

      protected:
        int m_startIndex{};
        int m_endIndex{};
        PrimitiveBuffer m_payloadData;
        virtual void loadImpl()
        {
        }

      private:
        std::filesystem::path m_filename;
        bool m_alreadyLoaded = false;
        bool m_inUse = false;
    };
    class ResourceManager
    {
      public:
        explicit ResourceManager(SharedResources resourceContext,
                                 std::filesystem::path assemblyDir);

        void addResource(const std::filesystem::path & filename);
#if defined(GLADIUS_ENABLE_OPENVDB)
        void addResource(ResourceKey key, vdb::TriangleMesh && mesh);
        void addResource(ResourceKey key, openvdb::GridBase::Ptr && grid);
#endif
        void addResource(ResourceKey key, io::ImageStack && stack);
        void addResource(ResourceKey key, std::unique_ptr<BeamLatticeResource> && resource);
        void addResource(ResourceKey key, SpatialMeshData && spatialData);
        void addResource(ResourceKey key,
                         SpatialMeshData && spatialData,
                         MeshSdfEvaluationConfig const & evaluationConfig,
                         NanoVdbBuildPolicy const & nanovdbBuildPolicy);

        /**
         * \brief Loads all resources that have not been load yet
         * \note non blocking
         */
        void loadResources();

        /**
         * \brief Writes the primitive buffers if necessary
         * \param primitives The output target
         */
        void writeResources(Primitives & primitives);

        void clear();

        IResource & getResource(ResourceKey const & key) const;
        IResource * getResourcePtr(ResourceKey const & key);

        ResourceMap const & getResourceMap() const;

        bool hasResource(ResourceKey const & key) const;

        void deleteResource(ResourceKey const & key);
        
        /// Collect voxel grid build parameters from all SpatialMeshResource instances
        /// @return Vector of build parameters for resources that need voxel grid builds
        [[nodiscard]] std::vector<MeshVoxelGridBuildParams> collectVoxelGridBuildParams() const;

        /// Collect FWN aggregate build parameters from all SpatialMeshResource instances
        /// @return Vector of build parameters for resources that need FWN aggregate builds
        [[nodiscard]] std::vector<MeshFwnAggregateBuildParams> collectFwnAggregateBuildParams() const;

        /// Collect FWN sign-cache build parameters from all SpatialMeshResource instances
        /// @return Vector of build parameters for resources that need sign-cache builds
        [[nodiscard]] std::vector<MeshSignCacheBuildParams> collectSignCacheBuildParams() const;
        
        /// Publish the completed mesh voxel grids from the host primitive buffer.
        void markVoxelGridsBuilt(std::span<float const> primitiveData);

        /// Mark SpatialMeshResource FWN aggregates as built for successfully queued builds
        void markFwnAggregatesBuilt(std::vector<MeshFwnAggregateBuildParams> const & buildParams,
                                    size_t builtCount,
                                    std::span<float const> primitiveData = {});

        /// Advance SpatialMeshResource sign-cache progress for successfully queued build steps
        void markSignCacheBuildProgress(std::vector<MeshSignCacheBuildParams> const & buildParams,
                                        size_t queuedCount,
                                        std::span<float const> primitiveData = {});

      private:
        void increaseImageNumber();
        std::map<std::filesystem::path, ImageObject> m_textures;
        int m_nameCounter = 0;
        SharedResources m_resourceContext{nullptr};
        std::filesystem::path m_assemblyDir;

        ResourceMap m_resources;
        bool m_bufferChanged = false;
    };
}
